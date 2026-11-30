/*
 * mod-bot-tactics - PvP brain: warlock = RANGED role + KIT_WARLOCK_* + these hooks. This file holds the warlock layer
 * shared by the three trees (cast hold / fake cast, Howl of Terror, Fear with DR, Death Coil, Shadowfury, felhunter
 * Spell Lock / Devour Magic, Demonic Circle, Life Tap, healthstone, Drain Life, armor) and the Affliction rotation.
 * SpecWarlockDestruction.h / SpecWarlockDemonology.h add their rotations on top. The cast gate is the mage's
 * (MageCastOk / MeleeEta in SpecMageFrost.h): a cast starts only when it can finish.
 */

namespace BrainImpl
{
    enum : uint32
    {
        L_SB = 686, L_CORR = 172, L_COA = 980, L_COE = 1490, L_COEX = 18223, L_COT = 1714, L_UA = 30108,
        L_HAUNT = 48181, L_IMMO = 348, L_CONFLAG = 17962, L_CHAOS = 50796, L_INCIN = 29722, L_SOULFIRE = 6353,
        L_FEAR = 5782, L_HOWL = 5484, L_COIL = 6789, L_SFURY = 30283, L_LIFETAP = 1454, L_DRAINLIFE = 689,
        L_SBURN = 17877, L_FELARMOR = 28176, L_DEMONARMOR = 706, L_DCSUM = 48018, L_DCTP = 48020, L_META = 47241,
        L_IMMOAURA = 50589, L_DCHARGE = 54785, L_HSCREATE = 6201, L_SPELLLOCK = 19244, L_DEVOUR = 19505,
        L_SEARING = 5676, L_DEMEMP = 47193, L_SHADOWCLEAVE = 50581, L_SOULLINK = 19028, LA_SOULLINK = 25228,
        // auras
        LA_NIGHTFALL = 17941, LA_BACKLASH = 34936, LA_DECIMATION = 63167, LA_MOLTENCORE = 71165,
        LA_BACKDRAFT = 54277, LA_DCIRCLE = 62388
    };

    Kit MakeWarlockKit()
    {
        Kit k;
        k.ccHealer[0] = L_FEAR;
        k.ccShort = L_COIL;
        k.slowRanged = L_COEX;
        return k;
    }

    struct LockMem
    {
        uint32 baitMs = 0;
        uint32 fearMs = 0;
        uint32 petMs = 0;
        uint32 spellLockMs = 0;  // our felhunter's last Spell Lock: 24 s (the pet cooldown map let it recast after 8-11 s)
        uint32 tapMs = 0;
        // DoT re-apply limit vs a dispeller: when our last Corruption went on (and on whom); one gone within 8 s was
        // dispelled -> no second one before corrDispelMs + 8 s
        uint32 corrMs = 0;
        uint64 corrTgt = 0;
        uint32 corrDispelMs = 0;
        // fear window (LockFearWindow): the cast we started on our feared target (kept through the layer's "target in our
        // cc" cancel) and the rotation call that may hit through our own Fear (kill through it)
        uint64 winTgt = 0;
        uint32 winCastMs = 0;
        bool hitThrough = false;
        // warlock.fable_variant: when the opener last waited for the Succubus' Seduction
        uint32 sedHoldMs = 0;
        // warlock.r1 LR_KICK: the fake cast shown to a ready kick in melee (start, its cast time)
        uint32 kbaitMs = 0;
        uint32 kbaitCastMs = 0;
        // warlock.r1 LR_STUNWIN: when the rotation last ran inside a stun on our target (its cast is kept to the end)
        uint32 stunCastMs = 0;
        // warlock.r2 LR2_HEALFEAR: last Unstable Affliction put on the enemy healer ahead of a Fear
        uint32 healUaMs = 0;
        // warlock.r3 LR3_DECURSE: our last curse (target, cast time) and a target whose curse was dispelled (hold until)
        uint64 curseTgt = 0;
        uint32 curseMs = 0;
        uint64 curseHoldTgt = 0;
        uint32 curseHoldUntil = 0;
    };
    std::mutex g_lockLock;
    std::unordered_map<uint64, LockMem> g_lockMem;
    std::unordered_map<uint64, bool> g_lockPetTop;  // WAF_PETHP: bench prep summoned the matchup demon for these warlocks

    LockMem& LockOf(Ctx& c)
    {
        std::lock_guard<std::mutex> lock(g_lockLock);
        return g_lockMem[c.bot->GetGUID().GetRawValue()];
    }

    // ------------------------------------------------------------------------------------------------
    // warlock.fable_variant (Affliction only, bits; 0 = the rules before). Found in the lost duels vs Unholy DK (0/32),
    // Protection warrior (2/32) and Discipline priest (E:\WoW\build\fable_aff.md):
    //   WAF_STAND   no kite without a gap to win (39 of 50 free seconds running vs the warrior, 0.4 UA per duel; vs the DK
    //              0 UA / Haunt / Drain Life in 31 duels): stand and cast the whole rotation with the melee on us, a cast
    //              is not dropped "because the melee arrives". Run only while we are free, the melee is snared and its gap
    //              closer is down. A ready kick: UA / Haunt go anyway, Drain Life / Shadow Bolt / Fear after a fire fake
    //              cast. Curse of Agony instead of Curse of Exhaustion. Fel Domination resummon under the melee.
    //   WAF_FEAR    Fear the melee on us (0 casts in 95 duels: "no interrupt in reach" never held) once its free break
    //              (Berserker Rage / Lichborne - Howl of Terror baits them) is on cooldown.
    //   WAF_WINDOW  fear / coil window: instants and the circle first and on the way; the full rotation into a control that
    //              damage does not break (Death Coil); no run into Intercept / Death Grip range.
    //   WAF_REFLECT nothing targeted into Spell Reflection (Curse of Weakness takes it off) or Anti-Magic Shell.
    //   WAF_SUSTAIN Drain Life as the filler under a melee, Shadow Ward vs DK / warlock, Death Coil at 80%, Life Tap and
    //              the wand at the dry end (5 of 5 priest losses: 42-102 s at 0-5% mana doing nothing).
    //   WAF_CIRCLE  Demonic Circle whenever nobody is in melee reach (0.2 per DK duel before); teleport only to a circle
    //              12+ yd from the melee.
    //   WAF_MANA    vs a lone healer: Drain Mana as the filler while the DoTs are up and it has mana.
    //   WAF_PETHP   bench only: the matchup demon the bench prep summons comes with 0-1% health (26 of 31 DK duels) and
    //              dies to the first hit, Soul Link with it - full health at the first tick.
    //   WAF_SUCC    Seduction as control vs a melee: before the DoTs go on (opener, DoTs gone), UA / Corruption / curse
    //              into it; the Succubus stops attacking and is not moved while she channels (Core.h PetAttack).
    // ------------------------------------------------------------------------------------------------
    enum : uint32
    {
        WAF_STAND = 1, WAF_FEAR = 2, WAF_WINDOW = 4, WAF_REFLECT = 8, WAF_SUSTAIN = 16, WAF_CIRCLE = 32, WAF_MANA = 64,
        WAF_PETHP = 128, WAF_SUCC = 256, WAF_ANY = 511,
        // night round 2026-11-18 (E:\WoW\build\fable_ranged_rogue.md):
        //   WAF_DOTS  our own CC window (Howl / Fear / Death Coil) is used for the DoTs first: Corruption, the curse (Agony
        //            on a stealth class), Unstable Affliction, Haunt - then distance / bandage. Curse of Agony instead of
        //            Curse of Exhaustion on a rogue / cat (a ticking DoT breaks Vanish / Prowl).
        //   WAF_HOLD  snared ourselves with a melee on us: the run wins nothing - stand, DoTs and Drain Life through it.
        //   WAF_TURRET a free melee on us that we cannot leave (we are snared, it has Hand of Freedom, or it is simply not
        //            slower than us) and no kick ready in its reach: stand and cast the rotation instead of running with two
        //            instants (8 s at 0 yd from a rogue without one cast). The Frost mage's MF_CAST won Ret 24-8 vs 15-17.
        WAF_DOTS = 512, WAF_HOLD = 1024, WAF_TURRET = 2048,
        L_DRAINMANA = 5138, L_COW = 702, L_SWARD = 6229, L_SHOOT = 5019, A_SPELLREFLECT = 23920, A_AMS = 48707
    };

    // WAF_DOTS: a class that restealths (Vanish, Prowl) unless something ticks on it
    inline bool AffStealthClass(Unit* u) { return u->getClass() == CLASS_ROGUE || u->getClass() == CLASS_DRUID; }

    inline bool AffV(Ctx& c, uint32 bit)
    {
        if (c.bot->getClass() != CLASS_WARLOCK || c.s->tab != 0)
            return false;
        uint32 const v = uint32(Pm(c, PRM_WARLOCK_FABLE_VARIANT));
        if ((v & bit) != 0)
            return true;
        // WAF_HOLD = WAF_STAND, but only against a rogue or a death knight (the stand lost to warriors: 0-32 vs 5-27)
        if (bit == WAF_STAND && (v & WAF_HOLD) && c.enemies.size() == 1)
            return c.enemies[0]->getClass() == CLASS_ROGUE || c.enemies[0]->getClass() == CLASS_DEATH_KNIGHT;
        return false;
    }

    // ------------------------------------------------------------------------------------------------
    // warlock.r1 (Warlock R1, all three trees; bits, 0 = off; E:\WoW\build\FABLE_WARLOCK_R1.md)
    //   LR_KICK      the stand-and-cast rule (WAF_TURRET / Destruction 4096) no longer waits for "no kick ready": a rogue
    //                kicked 0.3x, a death knight 0.2x per duel, and the warlock stood 16 of 24 free seconds within 5 yd of
    //                the death knight with 0.3 Unstable Afflictions and 0 Drain Lifes. A fake cast of the other school
    //                first (Searing Pain; Destruction: Shadow Bolt); un-kicked -> the real casts are free for 9 s, kicked
    //                -> the kick's cooldown clears the threat. Fear on the melee on us in that time too.
    //   LR_CHAIN     Fear is cast inside our own Death Coil / Howl of Terror on the target, to land as it ends (0 Fear casts
    //                in 448 Affliction duels vs rogue / death knight / Protection warrior; the 3 s Coil was used to run).
    //   LR_STUNWIN   our stun on the target (Shadowfury, Felguard Intercept) is a cast window: stand, Immolate / Conflagrate
    //                / Chaos Bolt (the Destruction warlock walked "out of dead zone" for the 3 s, 0 casts).
    //   LR_HEALERPET Felhunter, not Succubus, when the enemy team has a healer (Spell Lock, Devour Magic).
    //   LR_TONGUES   Curse of Tongues, not Curse of Agony, on an enemy healer that is not the kill target.
    //   LR_STONE     a healthstone is made before the fight (arena preparation, duel countdown when the buffs are up).
    // ------------------------------------------------------------------------------------------------
    enum : uint32 { LR_KICK = 1, LR_CHAIN = 2, LR_STUNWIN = 4, LR_HEALERPET = 8, LR_TONGUES = 16, LR_STONE = 32 };

    inline bool LockR1(Ctx& c, uint32 bit)
    {
        return c.bot->getClass() == CLASS_WARLOCK && (uint32(Pm(c, PRM_WARLOCK_R1)) & bit) != 0;
    }

    // (no Ctx, or a Ctx without a param row: bench prep, arena preparation, the duel countdown)
    inline bool LockR1Row(Player* bot, uint32 bit)
    {
        return (uint32(PrmRow(bot->GetGUID().GetRawValue(), CLASS_WARLOCK, AiFactory::GetPlayerSpecTab(bot))[PRM_WARLOCK_R1].load(
                    std::memory_order_relaxed)) & bit) != 0;
    }

    // ------------------------------------------------------------------------------------------------
    // warlock.r2 (Arena R2, Affliction / Destruction; bits, 0 = off; E:\WoW\build\FABLE_ARENA_R2.md)
    //   LR2_PREPPET  the matchup demon really comes out in the arena preparation. The real summon (10 s, 0.5 s with Fel
    //                Domination) never finished there - the old AI's own summon of the 2.5th second won: Destruction
    //                fought every 2v2 match with an Imp (0 Spell Locks, 0 Devour Magics, 0 Seductions), Affliction with
    //                whatever the old AI had out. Destruction with Improved Succubus (the premade = the Icy Veins 2v2
    //                build with Glyph of Succubus): Succubus; a healer on the other team otherwise: Felhunter.
    //   LR2_SEDUCE   team fight: Seduction on the enemy healer that is not the kill target (guide: "double CC by
    //                yourself, using Seduction on 1 target and Shadowfury into Fear on your kill target").
    //   LR2_HEALFEAR Fear on the enemy healer that is not the kill target whenever the cast is safe and the fear DR
    //                allows - not only with the kill target below 50% (0.3 Fears per 2v2 match; guide: "always keep
    //                someone in a Fear while covered by Unstable Affliction"). Affliction: UA on it first.
    //   LR2_NOEXH    a team fight with our healer alive, or standing under a melee (turret): Curse of Agony, not Curse of
    //                Exhaustion (12.8 per match on the warrior; a priest cannot dispel a curse, so Agony is the one DoT
    //                that stays, and the snared warrior put the layer into its kite: 33 "move kite" per match).
    //   64           with LR2_PREPPET: a Destruction warlock with Improved Succubus takes the Succubus (without the bit: Felhunter
    //                vs a healer team, as Affliction)
    //   LR2_NOBAIT   team fight: no fake cast before the casts under a melee. Pummel was cast 0.56 times per match, the
    //                Searing Pain fake cast 7.2 times (1.5 s each, and every real cast waited for it).
    //   LR2_DRAINMANA Affliction, team fight: Drain Mana on the enemy healer as the filler once the DoTs are up and we
    //                are not hurt (3% of its mana per second; a 2v2 is decided by healer mana - FABLE_ARENA_R1.md F1).
    // ------------------------------------------------------------------------------------------------
    enum : uint32 { LR2_PREPPET = 1, LR2_SEDUCE = 2, LR2_HEALFEAR = 4, LR2_NOEXH = 8, LR2_DRAINMANA = 16, LR2_NOBAIT = 32 };

    // a team fight (not a duel) with a healer of ours alive
    inline bool LockTeamFight(Ctx& c)
    {
        return !c.bot->duel && c.enemies.size() >= 2 && c.healer && c.healer != c.bot;
    }

    inline bool LockR2(Ctx& c, uint32 bit)
    {
        return c.bot->getClass() == CLASS_WARLOCK && (uint32(Pm(c, PRM_WARLOCK_R2)) & bit) != 0;
    }

    inline bool LockR2Row(Player* bot, uint32 bit)
    {
        return (uint32(PrmRow(bot->GetGUID().GetRawValue(), CLASS_WARLOCK, AiFactory::GetPlayerSpecTab(bot))[PRM_WARLOCK_R2].load(
                    std::memory_order_relaxed)) & bit) != 0;
    }

    // ------------------------------------------------------------------------------------------------
    // warlock.r3 (WARLOCK_R2.md; bits, 0 = off). Owner 2026-11-25: he plays Affliction himself and finds the warlock bots
    // "stupid" - they stand in melee range instead of kiting while they DoT, and Fear the wrong target.
    //   LR3_KITEDOT the stand-and-cast rule (WAF_TURRET) yields while an instant is due: Corruption / a curse missing on
    //               any enemy in reach, Curse of Exhaustion missing on the melee chasing us, a Nightfall proc. The ranged
    //               layer then kites and puts the instant out on the move (one per GCD); the cast-time spells (UA, Haunt,
    //               Drain Life) still go out standing once every instant is up. The melee on us gets Curse of Exhaustion
    //               in a team fight too (warlock.r2 bit 8 gives it Curse of Agony) once our Corruption ticks on it.
    //               (Corruption, Curse of Agony / Exhaustion / Tongues are instant: wowhead.com/wotlk spell=47813, 47864,
    //               18223, 11719; Curse of Exhaustion: -30% run speed for 12 s; one curse per warlock and target.)
    //   LR3_FEAR    Fear picks. The enemy healer is feared only clean (no DoT on it: Fear breaks on damage - in 3.3.5 after a
    //               damage pool, see LockFearWindowOf; warcraft.wiki.gg "Fear (mechanic)") and at full DR (warcraft.wiki.gg
    //               "Diminishing returns": 100 / 50 / 25 % / immune, 15 s reset, Fear / Howl / Seduction / Blind / Scream
    //               share the Fear group in AC), with the kill target below 50%, or below 70% while it casts a heal. A
    //               melee on our healer (below 60%) is feared as a peel - a dotted one too, the 1-3 s it buys is the point.
    //               The R2 "fear the healer whenever safe" path (warlock.r2 bit 4) also needs a clean healer at full DR.
    //   LR3_PEEL    Death Coil (3 s horror, damage does not break it, 30 yd, 2 min: wowhead.com/wotlk/spell=47860) on a melee
    //               on our healer below 50%, and on the enemy healer casting a heal while the kill target is below 30%;
    //               Howl of Terror (instant with Improved Howl of Terror, 10 yd, up to 5 targets: spell=17928) with two
    //               free enemies in reach.
    //   LR3_LOCK    the Felhunter's Spell Lock (24 s, 3 s school lockout on a player: wowhead.com/wotlk/spell=19647) on an
    //               enemy healer only for a heal that matters (its target below 70%, or our kill target below 55%) or a CC
    //               cast - not the first top-up of the match.
    //   LR3_STONE   healthstone below core.potion_hp + 5 when attacked, then a healing potion below 30% (a healthstone
    //               does not share the potion cooldown in 3.3.5: wowhead.com/wotlk/item=36892 Fel Healthstone, 2 min own
    //               cooldown). No potion in a duel (core.no_duel_potions). Soulshatter (spell=29858: -50% threat, NPCs
    //               only) does nothing against players or their commanded pets and is not used.
    //   LR3_TAP     safe Life Tap (spell=57946, health for mana, on the GCD): only while the health left covers the
    //               pressure on us (no attacker: 60%, one: 65%, two or our healer gone / controlled: 80-85%); top-ups
    //               to 70% mana in a lull (nobody on us, no melee in 15 yd, health above 75%, every DoT up).
    //   LR3_CLEAN   team fight: the enemy healer that is not the kill target keeps no DoT of ours - only Curse of Tongues
    //               (no damage: spell=11719) - so a Fear on it lasts its full time.
    //   LR3_DECURSE a curse of ours gone within 1.5-8 s of the cast was dispelled (Remove Curse of a mage / druid,
    //               Cleanse Spirit of a shaman; a Frost mage decursed our Curse of Agony 34 times per smoke match = 34 of
    //               our GCDs): no curse on that target for 10 s.
    //   LR3_LOCKKITE only the Shadow-lockout half of LR3_KITEDOT: kite while a kick has our Shadow school locked (Kick 5 s:
    //               wowhead.com/wotlk/spell=1766), stand and cast otherwise. (Bench6: the instant-due kite cost damage - vs
    //               rogue + Disc 50k vs 75k per match, vs Feral + Disc 5-11 vs 8-8 - as the R1 stand rule had found.)
    // ------------------------------------------------------------------------------------------------
    enum : uint32
    {
        LR3_KITEDOT = 1, LR3_FEAR = 2, LR3_PEEL = 4, LR3_LOCK = 8,
        LR3_STONE = 16, LR3_TAP = 32, LR3_CLEAN = 64, LR3_DECURSE = 128, LR3_LOCKKITE = 256,
        LR3_PEELANY = 512  // the Fear / Death Coil peels (bits 2 / 4) also for a teammate that is not our healer
    };

    inline bool LockR3(Ctx& c, uint32 bit)
    {
        return c.bot->getClass() == CLASS_WARLOCK && (uint32(Pm(c, PRM_WARLOCK_R3)) & bit) != 0;
    }

    // the next application of id on t lands at full duration (DR level 1)
    inline bool LockDrFull(Unit* t, uint32 id)
    {
        SpellInfo const* si = id ? sSpellMgr->GetSpellInfo(id) : nullptr;
        if (!si)
            return false;
        DiminishingGroup g = GetDiminishingReturnsGroupForSpell(si, false);
        return g == DIMINISHING_NONE || t->GetDiminishing(g) == DIMINISHING_LEVEL_1;
    }

    // LR3_CLEAN: e is the enemy healer we keep clean for the Fear
    inline bool LockR3Clean(Ctx& c, Unit* e)
    {
        if (TeamKeepClean(c, e))
            return true;  // team.lock bit 1
        Player* p = e->ToPlayer();
        return p && LockR3(c, LR3_CLEAN) && !c.bot->duel && c.enemies.size() >= 2 && IsHealerP(p) && c.co &&
               c.co->kill != p->GetGUID() && Rank(c, L_FEAR);
    }

    // LR3_KITEDOT: a free melee chasing us (its victim is us) that Curse of Exhaustion should slow
    inline bool LockR3Chaser(Ctx& c, Unit* e)
    {
        Player* p = e->ToPlayer();
        return p && LockR3(c, LR3_KITEDOT) && IsMeleeP(p) && p->GetVictim() == c.bot && Dist(c.bot, p) < 15.0f && !Controlled(p) &&
               !Slowed(p) && !p->HasAura(A_HOF) && !p->HasAura(A_BLADESTORM);
    }

    // a demon summon (Imp, Voidwalker, Succubus, Felhunter, Felguard)
    inline bool LockDemonSummon(uint32 id) { return id == 688 || id == 697 || id == 712 || id == 691 || id == 30146; }

    // LR2_PREPPET: a Destruction warlock with Improved Succubus (18754-18756) plays the Succubus in a team fight
    inline bool LockSuccBuild(Player* bot)
    {
        if (AiFactory::GetPlayerSpecTab(bot) != 2)
            return false;
        // (a passive talent is not in the spell book: HasSpell is false for it - first run: Felhunter in 4 of 4 matches)
        for (uint32 id : {18754u, 18755u, 18756u})
            if (bot->HasTalent(id, bot->GetActiveSpec()) || bot->HasAura(id) || bot->HasSpell(id))
                return true;
        return false;
    }

    // the melee's free fear break (Berserker Rage, Lichborne) is ready: a cast Fear would be wasted
    inline bool LockFreeBreak(Player* m, bool wotf = false)
    {
        if (wotf && m->HasSpell(WOTF) && m->GetSpellCooldownDelay(WOTF) == 0)
            return true;
        for (uint32 id : {uint32(A_BERSERKER_RAGE), uint32(A_LICHBORNE)})
            if (m->HasSpell(id) && m->GetSpellCooldownDelay(id) == 0)
                return true;
        return false;
    }

    // LR_KICK: the fake cast went through un-kicked - the real casts are free for a while
    bool LockKickFree(Ctx& c)
    {
        if (LockR2(c, LR2_NOBAIT) && LockTeamFight(c))
            return true;
        if (!LockR1(c, LR_KICK))
            return false;
        LockMem& lm = LockOf(c);
        return lm.kbaitMs && c.now - lm.kbaitMs >= lm.kbaitCastMs + 150 && c.now - lm.kbaitMs < 9000;
    }

    // LR_KICK: the fake cast into a ready kick in melee reach (other school: a kick on it costs us nothing we need)
    bool LockKickBait(Ctx& c, Unit* t, uint32 flavorBait)
    {
        LockMem& lm = LockOf(c);
        if (lm.kbaitMs && c.now - lm.kbaitMs < 9000)
            return false;
        uint32 const bait = c.s->tab != 2 && Rank(c, L_SEARING) ? uint32(L_SEARING) : flavorBait;
        if (!Rank(c, bait) || t->HasAura(A_SPELLREFLECT) || t->HasAura(A_AMS) || t->HasAura(A_CLOAK))
            return false;
        if (Cast(c, t, bait, "bait cast (kick respect)"))
        {
            lm.kbaitMs = c.now;
            lm.kbaitCastMs = CastMsOf(c, bait);
            return true;
        }
        return false;
    }

    // LR_STUNWIN: > 0 while a rotation runs inside a stun on our target = ms of that stun left + 600 (a cast that ends
    // just after the stun is started: the target has to see it and kick within the 0.6 s)
    thread_local int32 g_lockStunWinMs = 0;

    // LR_STUNWIN: our target sits in a stun that damage does not break (Shadowfury, Felguard Intercept, a partner's
    // stun), in range and sight: a cast window. Returns the ms left (0 = no window).
    int32 LockStunWindow(Ctx& c, Player* tgt, Player* onMe)
    {
        if (!LockR1(c, LR_STUNWIN) || !tgt || !tgt->HasAuraType(SPELL_AURA_MOD_STUN) || InBreakableCc(tgt) || DamageImmune(tgt) ||
            tgt->HasAura(A_CLOAK) || (onMe && onMe != tgt) || Dist(c.bot, tgt) > 34.0f || !Los(c.bot, tgt))
            return 0;
        int32 const left = HardCcLeft(tgt);
        return left >= 700 ? left : 0;
    }

    // WAF_TURRET (see the enum)
    bool LockTurret(Ctx& c)
    {
        // (Destruction: its own bit 4096, same rule)
        if (!AffV(c, WAF_TURRET) &&
            !(c.bot->getClass() == CLASS_WARLOCK && c.s->tab == 2 && (uint32(Pm(c, PRM_WARLOCK_FABLE_VARIANT)) & 4096u) != 0))
            return false;
        Player* bot = c.bot;
        Player* on = MeleeOn(c, bot, 8.0f);
        if (!on || Rooted(on) || PhysImmune(on) || Hp(bot) < 25.0f || on->HasAura(A_BLADESTORM))
            return false;
        // (LR_KICK: a ready kick gets the fake cast - the turret callers do that - instead of ending the turret)
        if (KickThreat(c, 1700) && !LockR1(c, LR_KICK) && !LockKickFree(c))
            return false;
        return Slowed(bot) || on->HasAura(A_HOF) || (!Slowed(on) && on->GetSpeedRate(MOVE_RUN) >= bot->GetSpeedRate(MOVE_RUN) - 0.01f);
    }

    // WAF_REFLECT: a targeted spell on u comes back (Spell Reflection) or does not land (Anti-Magic Shell)
    inline bool AffNoTarget(Unit* u) { return u->HasAura(A_SPELLREFLECT) || u->HasAura(A_AMS); }

    // a gap closer of m (Intercept, Death Grip) is ready within ms
    bool AffGapSoon(Player* m, uint32 ms)
    {
        for (GapCloserInfo const& g : ENEMY_GAPCLOSERS)
            if (m->getClass() == g.cls && m->HasSpell(g.spell) && m->GetSpellCooldownDelay(g.spell) <= ms)
                return true;
        // (Charge is not in the table: a Protection warrior charges in combat)
        return m->getClass() == CLASS_WARRIOR && m->HasSpell(57499) && m->HasSpell(11578) && m->GetSpellCooldownDelay(11578) <= ms;
    }

    // WAF_STAND: running from m wins nothing - fight where we stand
    bool AffStandNow(Ctx& c, Player* m)
    {
        if (!AffV(c, WAF_STAND) || !m || m->HasAura(A_BLADESTORM))
            return false;
        if (Slowed(c.bot) || !Slowed(m))
            return true;
        return AffGapSoon(m, 3000);
    }

    // WAF_STAND: a cast may start with a kick ready in reach - a short one always, a kickable one (Fear, a channel,
    // Shadow Bolt) only after a fake cast was shown in the last 8 s
    bool AffKickOk(Ctx& c, uint32 castMs, bool kickable)
    {
        if (!kickable || !KickThreat(c, castMs + 200))
            return true;
        LockMem& lm = LockOf(c);
        return lm.baitMs && c.now - lm.baitMs < 8000;
    }

    // the fake cast for it: fire school, in melee too
    bool AffBait(Ctx& c, Unit* t)
    {
        LockMem& lm = LockOf(c);
        if ((lm.baitMs && c.now - lm.baitMs < 8000) || AffNoTarget(t))
            return false;
        if (Cast(c, t, L_IMMO, "bait cast (fake cast)"))
        {
            lm.baitMs = c.now;
            return true;
        }
        return false;
    }

    // WAF_PETHP: see above; only a demon the bench prep summoned (LockMatchupPet instant)
    void AffPetTopUp(Ctx& c)
    {
        if (!AffV(c, WAF_PETHP))
            return;
        Pet* pet = c.bot->GetPet();
        if (!pet || !pet->IsAlive())
            return;
        {
            std::lock_guard<std::mutex> lock(g_lockLock);
            auto it = g_lockPetTop.find(c.bot->GetGUID().GetRawValue());
            if (it == g_lockPetTop.end())
                return;
            g_lockPetTop.erase(it);
        }
        pet->SetFullHealth();
        Act(c, "bench: matchup demon to full health");
    }

    // Soul Link (talent 19028, 20% of our damage taken goes to the demon): needs a live demon, drops with it. true = it
    // went out. (owner 2026-11-17: the brain never cast it - the old AI's in-combat trigger is not run under the brain)
    bool LockSoulLink(Ctx& c, char const* what)
    {
        Player* bot = c.bot;
        AffPetTopUp(c);
        Pet* pet = bot->GetPet();
        if (!bot->HasSpell(L_SOULLINK) || !pet || !pet->IsAlive() || bot->HasAura(L_SOULLINK) || bot->HasAura(LA_SOULLINK))
            return false;
        return Cast(c, bot, L_SOULLINK, what);
    }

    // our curse on t (one curse per warlock and target)
    bool HasOurCurse(Ctx& c, Unit* t)
    {
        for (uint32 cu : {L_COA, L_COE, L_COEX, L_COT})
            if (uint32 id = Rank(c, cu))
                if (t->HasAura(id, c.bot->GetGUID()))
                    return true;
        return false;
    }

    // warlock.r3 LR3_DECURSE: t's curse was dispelled lately - no new one yet. Also notes the dispel: our last curse went
    // on t 1.5-8 s ago and is gone.
    bool LockCurseHeld(Ctx& c, Unit* t)
    {
        if (!LockR3(c, LR3_DECURSE))
            return false;
        LockMem& lm = LockOf(c);
        uint64 const tg = t->GetGUID().GetRawValue();
        if (lm.curseTgt == tg && lm.curseMs && c.now - lm.curseMs > 1500 && c.now - lm.curseMs < 8000 && !HasOurCurse(c, t))
        {
            lm.curseHoldTgt = tg;
            lm.curseHoldUntil = c.now + 10000;
            lm.curseMs = 0;
        }
        return lm.curseHoldTgt == tg && int32(lm.curseHoldUntil - c.now) > 0;
    }

    // LR3_DECURSE: a curse of ours went on t
    void LockCurseCast(Ctx& c, Unit* t)
    {
        LockMem& lm = LockOf(c);
        lm.curseTgt = t->GetGUID().GetRawValue();
        lm.curseMs = c.now ? c.now : 1;
    }

    // Dots shared by the trees: Corruption, the curse (Exhaustion on a free melee, Elements / Agony otherwise).
    // Instants: usable on the move.
    bool LockDots(Ctx& c, Unit* t, bool corruption, uint32 curse, char const* tag)
    {
        Player* bot = c.bot;
        // warlock.r3 LR3_CLEAN: the enemy healer we fear stays clean - Curse of Tongues only
        if (LockR3Clean(c, t))
        {
            if (HasOurCurse(c, t) || LockCurseHeld(c, t) || !Cast(c, t, L_COT, "curse of tongues (healer kept clean)"))
                return false;
            LockCurseCast(c, t);
            return true;
        }
        if (corruption && Rank(c, L_CORR) && !t->HasAura(Rank(c, L_CORR), bot->GetGUID()))
        {
            // mv22 Destro vs Shadow priest: the priest dispelled every Corruption (8 per duel) and the warlock re-dotted
            // into it until out of mana. Ours gone within 8 s of the cast = dispelled: no re-dot for 8 s, the fire /
            // shadow casts go first.
            LockMem& lm = LockOf(c);
            uint64 tg = t->GetGUID().GetRawValue();
            if (lm.corrTgt == tg && lm.corrMs && c.now - lm.corrMs < 8000 && c.now - lm.corrMs > 1500)
            {
                lm.corrDispelMs = c.now;
                lm.corrMs = 0;
            }
            // (not for Affliction: Unstable Affliction punishes the dispel and its damage is the DoTs - casters47 Aff vs Shadow
            // priest: 63 Corruptions per 32 rounds, old 124, 13-19 vs old 17-15)
            bool hold = !Rank(c, L_UA) && lm.corrTgt == tg && lm.corrDispelMs && c.now - lm.corrDispelMs < 8000;
            if (!hold && Cast(c, t, L_CORR, "corruption"))
            {
                lm.corrMs = c.now;
                lm.corrTgt = tg;
                return true;
            }
        }
        // warlock.r3 LR3_KITEDOT: the melee chasing us is slowed (replaces our Curse of Agony on it); a rogue / cat only
        // with our Corruption ticking (WAF_DOTS: a ticking DoT keeps it out of Vanish / Prowl)
        if (LockR3Chaser(c, t) && Rank(c, L_COEX) && !t->HasAura(Rank(c, L_COEX), bot->GetGUID()) &&
            (!AffStealthClass(t) || !Rank(c, L_CORR) || t->HasAura(Rank(c, L_CORR), bot->GetGUID())) &&
            !LockCurseHeld(c, t) && Cast(c, t, L_COEX, "curse of exhaustion (kite)"))
        {
            LockCurseCast(c, t);
            return true;
        }
        if (!HasOurCurse(c, t) && !LockCurseHeld(c, t))
        {
            Player* tp = t->ToPlayer();
            // warlock.r1 LR_TONGUES: team fight, an enemy healer that is not the kill target - Curse of Tongues (its heals
            // take 30% longer), not Curse of Agony
            if (tp && c.enemies.size() >= 2 && IsHealerP(tp) && LockR1(c, LR_TONGUES) && Rank(c, L_COT) &&
                c.co->kill != tp->GetGUID() && Cast(c, t, L_COT, "curse of tongues (healer)"))
            {
                LockCurseCast(c, t);
                return true;
            }
            // (warlock.r2 LR2_NOEXH: standing under it - the turret - nobody runs: the damage curse)
            if (tp && IsMeleeP(tp) && Rank(c, L_COEX) && !t->HasAura(A_HOF) && !(AffV(c, WAF_DOTS) && AffStealthClass(t)) &&
                !((g_castUnderMelee || LockTeamFight(c)) && LockR2(c, LR2_NOEXH)) && Cast(c, t, L_COEX, "curse of exhaustion"))
            {
                LockCurseCast(c, t);
                return true;
            }
            if (Cast(c, t, curse, tag))
            {
                LockCurseCast(c, t);
                return true;
            }
        }
        return false;
    }

    struct LockFlavor
    {
        uint32 mainSchool;  // a kick there costs us
        uint32 baitSpell;   // fake cast of the other school
    };

    // ------------------------------------------------------------------------------------------------
    // Pet by matchup (owner request 2026-11-13): Succubus vs a melee (Seduction peel), Felhunter vs casters / healers
    // (Spell Lock, Devour Magic). Swapped only out of combat when the opponent is known in advance (bench prep, arena
    // preparation, a duel before it starts); otherwise the default Felhunter stays. Demonology keeps its Felguard.
    // BotTactics.Brain.WarlockMatchupPet (default 1).
    // ------------------------------------------------------------------------------------------------
    std::atomic<bool> g_lockMatchPet{true};
    enum : uint32
    {
        L_SUM_FELHUNTER = 691, L_SUM_SUCCUBUS = 712, L_FELDOM = 18708, L_SEDUCTION = 6358,
        PET_FELHUNTER = 417, PET_SUCCUBUS = 1863, PET_FELGUARD = 17252
    };

    // instant = bench prep (triggered summon, like the bench's hunter pet restore); otherwise a real cast, with Fel
    // Domination first when it is ready. true = a summon went out / was started.
    bool LockMatchupPet(Player* bot, std::vector<Player*> const& opponents, bool instant)
    {
        if (!g_lockMatchPet.load(std::memory_order_relaxed) || bot->getClass() != CLASS_WARLOCK || opponents.empty() ||
            bot->IsInCombat() || !bot->IsAlive() || bot->IsMounted() || AiFactory::GetPlayerSpecTab(bot) == 1)
            return false;
        bool melee = false;
        for (Player* o : opponents)
            if (o && IsMeleeP(o))
                melee = true;
        // warlock.r1 LR_HEALERPET: a healer on the other team - the Felhunter (Spell Lock on the heal, Devour Magic on its
        // shields / our partner's CC). 2v2 replays, Affliction vs healer + melee: Succubus 9 of 66 won, Felhunter 7 of 18.
        bool const r2pet = LockR2Row(bot, LR2_PREPPET);
        if (melee && (LockR1Row(bot, LR_HEALERPET) || r2pet))
            for (Player* o : opponents)
                if (o && IsHealerP(o))
                    melee = false;
        // LR2_PREPPET: Destruction with Improved Succubus - the Succubus in every team fight
        if (r2pet && LockR2Row(bot, 64) && opponents.size() >= 2 && LockSuccBuild(bot))
            melee = true;
        // LR2_PREPPET: in the arena preparation the summon is a triggered one (the preparation is long enough for a real
        // summon, but the old AI's own summon and its movement there never let ours finish)
        if (r2pet && bot->InArena())
            instant = true;
        uint32 summon = melee ? L_SUM_SUCCUBUS : L_SUM_FELHUNTER;
        uint32 entry = melee ? PET_SUCCUBUS : PET_FELHUNTER;
        if (!bot->HasSpell(summon))
            return false;
        // LR2_PREPPET: the old AI (it runs through the preparation) starts its own summon as soon as our demon is out -
        // Destruction: Summon Imp, a 6 s cast that ended 3 s into the match and replaced our Felhunter in 8 of 8 matches.
        // Its cast is stopped here; the one that is still running at the gates is stopped in LockReflexes.
        if (r2pet)
            if (Spell* cs = bot->GetCurrentSpell(CURRENT_GENERIC_SPELL))
                if (LockDemonSummon(cs->GetSpellInfo()->Id) && cs->GetSpellInfo()->Id != summon)
                    bot->InterruptSpell(CURRENT_GENERIC_SPELL);
        Pet* pet = bot->GetPet();
        if (pet && pet->IsAlive() && pet->GetEntry() == entry)
            return false;
        if (instant)
        {
            if (bot->CastSpell(bot, summon, true) != SPELL_CAST_OK)
                return false;
            // (WAF_PETHP: this demon arrives with 0-1% health - AffPetTopUp, only with the switch on)
            std::lock_guard<std::mutex> lock(g_lockLock);
            g_lockPetTop[bot->GetGUID().GetRawValue()] = true;
            return true;
        }
        if (bot->GetCurrentSpell(CURRENT_GENERIC_SPELL) || bot->isMoving())
            return false;
        if (bot->HasSpell(L_FELDOM) && !bot->HasSpellCooldown(L_FELDOM) && !bot->HasAura(L_FELDOM))
            bot->CastSpell(bot, L_FELDOM, false);
        return bot->CastSpell(bot, summon, false) == SPELL_CAST_OK;
    }

    // LR2_PREPPET: the demon of the triggered summon arrives with 0-1% health (see WAF_PETHP) - in the arena preparation it
    // is topped up once, as the preparation does for every pet that is out
    void LockPrepPetTop(Player* bot)
    {
        Pet* pet = bot->GetPet();
        if (!pet || !pet->IsAlive() || bot->IsInCombat() || !LockR2Row(bot, LR2_PREPPET))
            return;
        {
            std::lock_guard<std::mutex> lock(g_lockLock);
            auto it = g_lockPetTop.find(bot->GetGUID().GetRawValue());
            if (it == g_lockPetTop.end())
                return;
            g_lockPetTop.erase(it);
        }
        pet->SetFullHealth();
    }

    // Demon dead in a fight (old AI: "pvp warlock pet dead" -> Fel Domination + summon; the brain never resummoned:
    // Fel Domination 0.01 per fight vs old 0.10-0.20, UNUSED_ABILITIES.md). Fel Domination first, then the demon of the
    // spec / matchup (Felguard for Demonology, Succubus vs a melee, else Felhunter); without Fel Domination ready only
    // when nothing can reach or kick us for the whole cast. A soul shard is needed (not for the Imp, never used here).
    bool LockResummon(Ctx& c)
    {
        Player* bot = c.bot;
        Pet* pet = bot->GetPet();
        if ((pet && pet->IsAlive()) || bot->IsMounted() || Casting(bot) || !bot->HasItemCount(6265, 1))
            return false;
        bool melee = false;
        for (Player* e : c.enemies)
            if (IsMeleeP(e))
                melee = true;
        // (LR_HEALERPET: the Felhunter when the enemy team has a healer, as in LockMatchupPet)
        if (melee && (LockR1(c, LR_HEALERPET) || LockR2(c, LR2_PREPPET)))
            for (Player* e : c.enemies)
                if (IsHealerP(e))
                    melee = false;
        if (LockR2(c, LR2_PREPPET) && LockR2(c, 64) && !c.world && !bot->duel && LockSuccBuild(bot))
            melee = true;
        uint32 summon = AiFactory::GetPlayerSpecTab(bot) == 1 && bot->HasSpell(30146)
                            ? 30146u
                            : (melee && bot->HasSpell(L_SUM_SUCCUBUS) ? uint32(L_SUM_SUCCUBUS) : uint32(L_SUM_FELHUNTER));
        if (!bot->HasSpell(summon))
            return false;
        bool felDom = bot->HasAura(L_FELDOM);
        bool felDomReady = !felDom && bot->HasSpell(L_FELDOM) && !bot->HasSpellCooldown(L_FELDOM);
        uint32 castMs = (felDom || felDomReady) ? 1000 : CastMsOf(c, summon);
        // (WAF_STAND: the 0.5 s Fel Domination summon goes out under the melee too - Soul Link needs the demon)
        if ((!MageCastOk(c, castMs) || InterruptThreat(c, castMs + 200)) && !(AffV(c, WAF_STAND) && (felDom || felDomReady)))
            return false;
        if (felDomReady && bot->CastSpell(bot, L_FELDOM, false) == SPELL_CAST_OK)
            Act(c, "fel domination");
        return Cast(c, bot, summon, "summon demon (pet died)");
    }

    // Felhunter: Spell Lock a heal / CC / long cast in its reach, Devour Magic a CC off a teammate or a buff off an enemy
    // Succubus: Seduction on a melee on us (peel), never on a target our DoTs would break it on, fear DR checked
    void LockPet(Ctx& c, Player* tgtNow = nullptr)
    {
        Player* bot = c.bot;
        Pet* pet = bot->GetPet();
        LockMem& lm = LockOf(c);
        if (!pet || !pet->IsAlive() || c.now - lm.petMs < 500)
            return;
        if (pet->GetEntry() == PET_SUCCUBUS)
        {
            uint32 sed = 0;
            for (uint32 id : {6358u})
                if (pet->HasSpell(id))
                    sed = id;
            // (warlock.r2 LR2_SEDUCE: while she casts / channels a Seduction the layer gives her no attack order)
            if (LockR2(c, LR2_SEDUCE))
                for (CurrentSpellTypes st : {CURRENT_GENERIC_SPELL, CURRENT_CHANNELED_SPELL})
                    if (Spell* ps = pet->GetCurrentSpell(st))
                        if (ps->GetSpellInfo()->Id == 6358)
                            c.s->petHoldUntil = c.now + 1000;
            if (!sed || pet->HasSpellCooldown(sed) || pet->GetCurrentSpell(CURRENT_GENERIC_SPELL))
                return;
            // WAF_SUCC: also on the melee's way in (the opener, before our DoTs are on it), not into a reflect / AMS
            bool const succ = AffV(c, WAF_SUCC);
            if (succ && pet->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
                return;
            // warlock.r2 LR2_SEDUCE: team fight - the enemy healer that is not the kill target. Glyph of Succubus (56250)
            // takes the DoTs off it; without the glyph only a healer with no DoT. Out of her reach / sight she walks there
            // (the attack order of the layer is held meanwhile, and while she channels).
            if (LockR2(c, LR2_SEDUCE) && c.enemies.size() >= 2 && !c.world && !bot->duel)
            {
                if (pet->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
                {
                    c.s->petHoldUntil = c.now + 1000;
                    return;
                }
                bool const glyph = bot->HasAura(56250);
                Player* const kill = c.co->kill ? ObjectAccessor::FindPlayer(c.co->kill) : nullptr;
                for (Player* e : c.enemies)
                {
                    if (!IsHealerP(e) || e == kill || e == tgtNow || Controlled(e) || InBreakableCc(e) || FearImmune(e) ||
                        DamageImmune(e) || AffNoTarget(e) || (!glyph && BtPvp::HasDamageOverTime(e)) || !BtPvp::DrAllows(e, sed) ||
                        Dist(bot, e) > 45.0f)
                        continue;
                    if (pet->GetDistance(e) > 26.0f || !pet->IsWithinLOSInMap(e))
                    {
                        // (she is sent at it like an attack order - the pet AI chases - and stopped for the cast in reach)
                        if (pet->GetVictim() != e && pet->GetCharmInfo())
                        {
                            CharmInfo* ci = pet->GetCharmInfo();
                            pet->ClearUnitState(UNIT_STATE_FOLLOW);
                            if (pet->GetVictim())
                                pet->AttackStop();
                            ci->SetIsCommandAttack(true);
                            ci->SetIsAtStay(false);
                            ci->SetIsFollowing(false);
                            ci->SetIsCommandFollow(false);
                            ci->SetIsReturning(false);
                            pet->AI()->AttackStart(e);
                        }
                        c.s->petHoldUntil = c.now + 1200;
                        lm.petMs = c.now;
                        Act(c, "succubus: to the enemy healer (seduction)");
                        return;
                    }
                    pet->StopMoving();
                    if (BtPetCast(c, pet, e, sed, false) == SPELL_CAST_OK)
                    {
                        pet->AttackStop();
                        if (pet->GetCharmInfo())
                            pet->GetCharmInfo()->SetIsCommandAttack(false);
                        c.s->petHoldUntil = c.now + 2500;
                        lm.petMs = c.now;
                        Act(c, "seduction (enemy healer)");
                        return;
                    }
                }
            }
            for (Player* e : c.enemies)
            {
                if (!IsMeleeP(e) || Dist(e, bot) > (succ ? 30.0f : 8.0f) || Controlled(e) || InBreakableCc(e) || FearImmune(e) ||
                    BtPvp::HasDamageOverTime(e) || !BtPvp::DrAllows(e, sed) || pet->GetDistance(e) > 28.0f ||
                    !pet->IsWithinLOSInMap(e) || (succ && AffNoTarget(e)))
                    continue;
                if (BtPetCast(c, pet, e, sed, false) == SPELL_CAST_OK)
                {
                    if (succ)
                    {
                        // her own hit broke it 17 times in 30 duels
                        pet->AttackStop();
                        if (pet->GetCharmInfo())
                            pet->GetCharmInfo()->SetIsCommandAttack(false);
                    }
                    lm.petMs = c.now;
                    Act(c, "seduction (succubus peel)");
                    return;
                }
            }
            return;
        }
        uint32 lockId = pet->HasSpell(19647) ? 19647 : (pet->HasSpell(L_SPELLLOCK) ? L_SPELLLOCK : 0);
        if (lockId && !pet->HasSpellCooldown(lockId) && (!lm.spellLockMs || c.now - lm.spellLockMs >= 24000))
            for (Player* e : c.enemies)
            {
                Spell* sp = e->GetCurrentSpell(CURRENT_GENERIC_SPELL);
                if (!sp)
                    sp = e->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
                if (!sp)
                    continue;
                SpellInfo const* esi = sp->GetSpellInfo();
                bool channel = esi->IsChanneled();
                if (!channel && (sp->GetCastTime() < 1000 || sp->GetCastTimeRemaining() < 200))
                    continue;
                // in a duel any cast of a caster (a heal, Mind Blast, Vampiric Touch: the school lockout stops it - the old
                // warlock Spell Locked a Shadow priest 2.5x per round, the brain 1.2x, 18-14 vs 19-13)
                bool duelCaster = c.enemies.size() == 1 && !IsMeleeP(e) && e->getClass() != CLASS_HUNTER;
                if (!IsHealerP(e) && !duelCaster && !esi->IsPositive() && !BtPvp::IsCcSpell(esi) && sp->GetCastTime() < 1800 && !channel)
                    continue;
                if (pet->GetDistance(e) > 29.0f || !pet->IsWithinLOSInMap(e))
                    continue;
                // warlock.r3 LR3_LOCK: a team fight - the healer's heal only when it matters (its target below 70%, our kill
                // target below 55%) or a CC cast; the 24 s lock is not spent on a top-up
                if (LockR3(c, LR3_LOCK) && c.enemies.size() >= 2 && !bot->duel && IsHealerP(e) && !BtPvp::IsCcSpell(esi))
                {
                    Unit* ht = sp->m_targets.GetUnitTarget();
                    Player* const kill = c.co && c.co->kill ? ObjectAccessor::FindPlayer(c.co->kill) : tgtNow;
                    bool const matters = (esi->IsPositive() && ht && Hp(ht) < 70.0f) || (kill && Hp(kill) < 55.0f) ||
                                         (!esi->IsPositive() && ht && ht->IsFriendlyTo(bot));
                    if (!matters)
                        continue;
                }
                if (!MgKickGate(c, e, sp))  // mg.mode bit 4 (MindGames.h): early / late / save / skip
                    continue;
                if (BtPetCast(c, pet, e, lockId, false) == SPELL_CAST_OK)
                {
                    lm.petMs = c.now;
                    lm.spellLockMs = c.now ? c.now : 1;
                    Act(c, "spell lock (felhunter)");
                    return;
                }
            }
        // warlock.pet_r 4: Spell Lock without a cast is a 3 s silence - on the free enemy healer while another enemy is
        // below 35% (Fable S8: the healer was free in 81% of our kill windows, Spell Lock ready in 48% of the escapes)
        if ((uint32(Pm(c, PRM_WARLOCK_PET_R)) & 4u) && lockId && !pet->HasSpellCooldown(lockId) &&
            (!lm.spellLockMs || c.now - lm.spellLockMs >= 24000) && c.enemies.size() >= 2)
        {
            Player* low = nullptr;
            for (Player* e : c.enemies)
                if (Hp(e) < 35.0f && !DamageImmune(e) && !IsHealerP(e))
                    low = e;
            if (low)
                for (Player* e : c.enemies)
                    if (e != low && IsHealerP(e) && !Controlled(e) && !InBreakableCc(e) &&
                        !e->HasAuraType(SPELL_AURA_MOD_SILENCE) && pet->GetDistance(e) <= 29.0f && pet->IsWithinLOSInMap(e) &&
                        BtPetCast(c, pet, e, lockId, false) == SPELL_CAST_OK)
                    {
                        lm.petMs = c.now;
                        lm.spellLockMs = c.now ? c.now : 1;
                        Act(c, "spell lock (healer, kill window)");
                        return;
                    }
        }
        uint32 dev = 0;
        for (uint32 id : {48011u, 27277u, 27276u, 19736u, 19731u, 19505u})
            if (pet->HasSpell(id))
            {
                dev = id;
                break;
            }
        if (!dev || pet->HasSpellCooldown(dev))
            return;
        for (Player* a : c.allies)
            if ((a != bot || (uint32(Pm(c, PRM_WARLOCK_PET_R)) & 2u)) && DispelUseful(a, true) && pet->GetDistance(a) < 29.0f &&
                BtPetCast(c, pet, a, dev, false) == SPELL_CAST_OK)
            {
                lm.petMs = c.now;
                Act(c, "devour magic (teammate cc)");
                return;
            }
        // the felhunter devours for free: also a magic absorb shield (PW:Shield, Ice Barrier, Mana Shield, Sacred Shield) - the
        // old warlock devoured ~6x per duel vs a Shadow priest (10-6), the brain only worth-it buffs (casters40: 2-14)
        auto absorbUp = [](Player* e) {
            for (auto const& kv : e->GetAppliedAuras())
            {
                SpellInfo const* si = kv.second->GetBase()->GetSpellInfo();
                if (kv.second->IsPositive() && si->Dispel == DISPEL_MAGIC && si->HasAura(SPELL_AURA_SCHOOL_ABSORB))
                    return true;
            }
            return false;
        };
        for (Player* e : c.enemies)
            if ((StealWorth(e, Pm(c, PRM_TEAM_DISPEL_LEAN) > 0.5f, DispMust(c)) || absorbUp(e)) && pet->GetDistance(e) < 29.0f && pet->IsWithinLOSInMap(e) &&
                BtPetCast(c, pet, e, dev, false) == SPELL_CAST_OK)
            {
                lm.petMs = c.now;
                Act(c, "devour magic (enemy buff)");
                return;
            }
    }

    // warlock.r3 LR3_STONE: use the best healthstone (stone = true) or the best other healing item (a potion); off the GCD
    bool LockR3UseItem(Ctx& c, bool stone)
    {
        Player* bot = c.bot;
        Item* best = nullptr;
        int32 bestAmt = 0;
        uint32 bestSpell = 0;
        auto consider = [&](Item* it)
        {
            if (!it)
                return;
            ItemTemplate const* p = it->GetTemplate();
            if (p->Class != ITEM_CLASS_CONSUMABLE || p->RequiredLevel > bot->GetLevel() ||
                (p->Name1.find("Healthstone") != std::string::npos) != stone)
                return;
            for (uint8 i = 0; i < MAX_ITEM_PROTO_SPELLS; ++i)
            {
                if (p->Spells[i].SpellId <= 0 || p->Spells[i].SpellTrigger != ITEM_SPELLTRIGGER_ON_USE)
                    continue;
                SpellInfo const* si = sSpellMgr->GetSpellInfo(p->Spells[i].SpellId);
                if (!si || bot->HasSpellCooldown(si->Id))
                    continue;
                for (SpellEffectInfo const& eff : si->GetEffects())
                    if (eff.Effect == SPELL_EFFECT_HEAL && eff.BasePoints > bestAmt)
                    {
                        bestAmt = eff.BasePoints;
                        best = it;
                        bestSpell = si->Id;
                    }
            }
        };
        for (uint8 s = INVENTORY_SLOT_ITEM_START; s < INVENTORY_SLOT_ITEM_END; ++s)
            consider(bot->GetItemByPos(INVENTORY_SLOT_BAG_0, s));
        for (uint8 b = INVENTORY_SLOT_BAG_START; b < INVENTORY_SLOT_BAG_END; ++b)
            if (Bag* bag = bot->GetBagByPos(b))
                for (uint32 j = 0; j < bag->GetBagSize(); ++j)
                    consider(bag->GetItemByPos(j));
        if (!best || bot->CastSpell(bot, bestSpell, false, best) != SPELL_CAST_OK)
            return false;
        Act(c, stone ? "healthstone" : "healing potion (after the healthstone)");
        return true;
    }

    bool LockR3InstantDue(Ctx& c);  // (below, by the Affliction Maintain)

    // enemies on us (melee on us, a caster targeting us), not controlled
    int LockAttackers(Ctx& c)
    {
        int n = 0;
        for (Player* e : c.enemies)
            if (!Controlled(e) && (e->GetVictim() == c.bot || (e->GetTarget() == c.bot->GetGUID() && !IsMeleeP(e))))
                ++n;
        return n;
    }

    // warlock.r3 LR3_TAP: the health left covers the pressure on us (attackers = enemies on us, not controlled)
    bool LockR3TapSafe(Ctx& c, int attackers)
    {
        float const hp = Hp(c.bot);
        bool const healerOk = c.healer && c.healer != c.bot && !Controlled(c.healer) && ManaPct(c.healer) > 10.0f;
        if (attackers <= 0)
            return hp > 60.0f;
        if (attackers >= 2 || !healerOk)
            return hp > (attackers >= 2 ? 85.0f : 80.0f);
        return hp > 65.0f;
    }

    // Shared warlock reflexes (Maintain hook). true = done for this tick.
    bool LockReflexes(Ctx& c, Player* tgt, Player* onMe, float mana, LockFlavor const& fl)
    {
        Player* bot = c.bot;
        LockMem& lm = LockOf(c);
        float hp = Hp(bot);
        int attackers = 0;
        for (Player* e : c.enemies)
            if (!Controlled(e) && (e->GetVictim() == bot || (e->GetTarget() == bot->GetGUID() && !IsMeleeP(e))))
                ++attackers;
        bool attacked = attackers > 0 || onMe;
        AffPetTopUp(c);
        LockPet(c, tgt);
        bool const stand = AffV(c, WAF_STAND);

        // warlock.r2 LR2_PREPPET: a demon summon the old AI started in the preparation is still running and our demon is
        // out and alive - it would replace it (see LockMatchupPet)
        if (LockR2(c, LR2_PREPPET) && !c.world && !bot->duel)
            if (Spell* os = bot->GetCurrentSpell(CURRENT_GENERIC_SPELL))
                if (LockDemonSummon(os->GetSpellInfo()->Id) && bot->GetPet() && bot->GetPet()->IsAlive())
                {
                    bot->InterruptSpell(CURRENT_GENERIC_SPELL);
                    Act(c, "cancel demon summon (ours is out)");
                }
        // cast in flight: hold it while it lands before the melee / an interrupt; cancel otherwise (bait school stays)
        if (Spell* cs = CastingNow(bot))
        {
            int32 left = cs->GetCastTimeRemaining();
            bool bait = cs->GetSpellInfo()->GetSchoolMask() != fl.mainSchool && !BtPvp::IsCcSpell(cs->GetSpellInfo());
            // WAF_STAND: a short cast (UA, Haunt) or one after a shown fake cast is not dropped for a ready kick, and no
            // cast for an arriving melee
            bool const keepKick = stand && ((!BtPvp::IsCcSpell(cs->GetSpellInfo()) && cs->GetCastTime() <= 1600) ||
                                            (lm.baitMs && c.now - lm.baitMs < 10000));
            Unit* const ct = cs->m_targets.GetUnitTarget();
            // warlock.r1: LR_KICK - the fake cast was shown, the real casts are not dropped for the kick; LR_CHAIN - the
            // Fear started inside our own control on the target is kept (it cannot kick out of a horror / fear)
            // LR_STUNWIN - the cast started inside a stun on the target runs to its end
            bool const keepStun = LockR1(c, LR_STUNWIN) && lm.stunCastMs && c.now - lm.stunCastMs < 3000;
            bool const keepR1 = LockKickFree(c) || keepStun ||
                                (LockR1(c, LR_CHAIN) && cs->GetSpellInfo()->Id == Rank(c, L_FEAR) && ct &&
                                 lm.winTgt == ct->GetGUID().GetRawValue() && c.now - lm.winCastMs < 3000);
            if (left > 200 && ct && ct != bot && AffV(c, WAF_REFLECT) && ct->HasAura(A_SPELLREFLECT))
            {
                bot->InterruptSpell(CURRENT_GENERIC_SPELL);
                Act(c, "cancel cast (spell reflection)");
            }
            else if (!bait && !keepKick && !keepR1 && left > 200 && KickThreat(c, uint32(left)))
            {
                bot->InterruptSpell(CURRENT_GENERIC_SPELL);
                Act(c, "cancel cast (interrupt threat)");
            }
            else if (stand || keepStun || Rooted(bot) || BtPvp::IsCcSpell(cs->GetSpellInfo()) || MeleeEta(c) > float(left) / 1000.0f ||
                     LockTurret(c))
                return true;
            else
            {
                // the melee arrives first: drop it now so Howl / Death Coil / the kite can go out this tick
                bot->InterruptSpell(CURRENT_GENERIC_SPELL);
                Act(c, "cancel cast (melee arrives)");
            }
        }
        if (bot->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
        {
            // Drain Life / Drain Soul: through a melee only when we are rooted anyway; an interrupt in reach ends it
            // a kick in reach ends it (KickThreat: <= 10 yd, the kicker has the mana; a ranged silence only locks a school)
            // (WAF_STAND: Drain Life / Drain Mana are channelled under the melee - Fel Concentration)
            if (!stand && ((KickThreat(c, 600) && !LockKickFree(c)) || (MeleeEta(c) < 0.6f && !Rooted(bot) && !LockTurret(c))))
            {
                bot->InterruptSpell(CURRENT_CHANNELED_SPELL);
                Act(c, "cancel channel (threat)");
            }
            else
                return true;
        }

        RacialSustain(c, attacked);
        // warlock.r3 LR3_STONE: the healthstone first, a potion after it (own cooldowns); no potion in a duel
        if (LockR3(c, LR3_STONE) && attacked)
        {
            if (hp < Pm(c, PRM_CORE_POTION_HP) + 5.0f && LockR3UseItem(c, true))
                return true;
            if (hp < 30.0f && !(bot->duel && Pm(c, PRM_CORE_NO_DUEL_POTIONS) > 0.5f) && LockR3UseItem(c, false))
                return true;
        }

        // Demonic Circle: placed early in the fight (no enemy close), teleport when a melee sticks to us snared / rooted
        uint32 dcs = Rank(c, L_DCSUM);
        // WAF_CIRCLE: placed whenever nobody is in melee reach (a DK's Death Grip is "near" from the first tick: 0.2 circles
        // per DK duel); the teleport only to a circle that is 12+ yd from the melee, and also when its gap closer is down
        bool const vcircle = AffV(c, WAF_CIRCLE);
        // (WAF_DOTS: the circle costs a GCD - not while an enemy in reach has no Corruption of ours: in a 4 s Howl of Terror the
        // circle went first and the first DoT came 2.8 s into the window)
        bool dotsFirst = false;
        if (AffV(c, WAF_DOTS) && Rank(c, L_CORR))
            for (Player* e : c.enemies)
                if (!DamageImmune(e) && !e->HasAura(A_CLOAK) && !AffNoTarget(e) && Dist(bot, e) < 34.0f && Los(bot, e) &&
                    !e->HasAura(Rank(c, L_CORR), bot->GetGUID()))
                    dotsFirst = true;
        if (dcs && !dotsFirst && !bot->HasAura(LA_DCIRCLE) && (vcircle ? (!MeleeOn(c, bot, 6.0f) && (!tgt || !Rank(c, L_CORR) || tgt->HasAura(Rank(c, L_CORR), bot->GetGUID())))
                     : (!onMe && MeleeEta(c) > 3.0f)) &&
            Cast(c, bot, L_DCSUM, "demonic circle: summon"))
            return true;
        // warlock.circle_r bit 2 (Fable 2026-11-30: low with a melee on him, the circle was over 40 yd away - out of Teleport
        // range - for 12.5 of 15.5 free s per match): a circle over 34 yd away is placed again while no melee is near
        if (dcs && !dotsFirst && (uint32(Pm(c, PRM_WARLOCK_CIRCLE_R)) & 2) && bot->HasAura(LA_DCIRCLE) && !MeleeOn(c, bot, 8.0f) &&
            MeleeEta(c) > 2.0f)
            if (GameObject* oc = bot->GetGameObject(dcs))
                if (bot->GetDistance(oc) > 34.0f && Cast(c, bot, L_DCSUM, "demonic circle: summon (re-place)"))
                    return true;
        bool tpNow = Rooted(bot) || Slowed(bot) || hp < 50.0f;
        if (vcircle && onMe)
        {
            GameObject* circle = bot->GetGameObject(dcs);
            // warlock.circle_hp (owner 2026-11-28, as a warlock: "rely a lot on Demonic Circle + Fear and Coil to buy as much
            // time as possible" - the bot teleported 0.5x per 2 min match): a melee on us below this HP is left via the circle
            tpNow = circle && circle->GetDistance(onMe) >= 12.0f &&
                    (tpNow || hp < Pm(c, PRM_WARLOCK_CIRCLE_HP) || !AffGapSoon(onMe, 4000));
        }
        // never teleport to a circle we stand on (or next to): it must exist and be 10+ yd away
        GameObject* tpCircle = bot->GetGameObject(dcs);
        bool const circleFar = tpCircle && bot->GetDistance(tpCircle) >= 10.0f;
        if (onMe && circleFar && bot->HasAura(LA_DCIRCLE) && tpNow && Dist(bot, onMe) <= 6.0f &&
            Cast(c, bot, L_DCTP, "demonic circle: teleport", true))
        {
            c.s->kiteUntil = c.now + 1500;
            return true;
        }
        bool const vrefl = AffV(c, WAF_REFLECT);
        // WAF_DOTS: nothing into Cloak of Shadows (Corruption + Curse of Agony went into it right after a Death Coil), and on a
        // rogue / cat without our Corruption the DoT goes on before the control - Howl of Terror was trinketed and the clean
        // rogue Vanished into the next Cheap Shot
        bool const vdots = AffV(c, WAF_DOTS);
        if (vdots && onMe && AffStealthClass(onMe) && hp > 30.0f && !onMe->HasAura(A_CLOAK) && !InBreakableCc(onMe) && !Controlled(onMe) &&
            Rank(c, L_CORR) && !onMe->HasAura(Rank(c, L_CORR), bot->GetGUID()) && Cast(c, onMe, L_CORR, "corruption (before the control)"))
            return true;

        // Howl of Terror: free melee next to us (fear DR, not fear-immune); instant with the talent, else castable rooted
        int howlN = 0;
        for (Player* e : c.enemies)
            if (IsMeleeP(e) && !Controlled(e) && !FearImmune(e) && !InBreakableCc(e) && Dist(bot, e) <= 9.0f &&
                BtPvp::DrAllows(e, Rank(c, L_HOWL)) && !(vrefl && e->HasAura(A_AMS)) && !(vdots && e->HasAura(A_CLOAK)))
                ++howlN;
        // (Demo / Destro have no instant Howl: the 1.5 s cast goes out next to the melee unless a kick can stop it - the
        // gate "melee arrives after the cast" never held with the melee already on us: 0.01 Howls per fight vs old 0.75)
        if (howlN && (InstantNow(c, L_HOWL) || MageCastOk(c, CastMsOf(c, L_HOWL)) || !KickThreat(c, CastMsOf(c, L_HOWL) + 200)) &&
            Cast(c, bot, L_HOWL, "howl of terror"))
        {
            lm.fearMs = c.now;
            return true;
        }
        // Shadowfury (Destruction): stun a free melee arriving / on us
        if (onMe && !Controlled(onMe) && BtPvp::DrAllows(onMe, Rank(c, L_SFURY)) && CastAt(c, onMe, L_SFURY, "shadowfury"))
            return true;
        // Death Coil on a caster in a duel when we are hurt: a 3 s horror stops its casts and heals us (the old warlock
        // coiled the Shadow priest ~1x per round)
        // Howl of Terror on a caster in our face (a Shadow priest after its Scream / a mage after Blink in)
        for (Player* e : c.enemies)
            if (!IsMeleeP(e) && Dist(bot, e) <= 9.0f && !Controlled(e) && !InBreakableCc(e) && !FearImmune(e) && hp < 70.0f &&
                BtPvp::DrAllows(e, Rank(c, L_HOWL)) && Cast(c, bot, L_HOWL, "howl of terror (caster in reach)"))
                return true;
        if (!onMe && hp < 55.0f && c.enemies.size() == 1 && !IsMeleeP(c.enemies[0]) && !Controlled(c.enemies[0]) &&
            !InBreakableCc(c.enemies[0]) && BtPvp::DrAllows(c.enemies[0], Rank(c, L_COIL)) &&
            Cast(c, c.enemies[0], L_COIL, "death coil (caster)"))
            return true;
        // Death Coil: melee on us and we are hurt (horror + heal), or our healer's melee
        if (onMe && hp < LongPeelLine(c, AffV(c, WAF_SUSTAIN) ? 80.0f : 70.0f) && !Controlled(onMe) && !InBreakableCc(onMe) &&
            !(vrefl && AffNoTarget(onMe)) && !(vdots && onMe->HasAura(A_CLOAK)) && BtPvp::DrAllows(onMe, Rank(c, L_COIL)) &&
            Cast(c, onMe, L_COIL, "death coil (self-peel)"))
            return true;
        // Fear the melee on us (cast: only when it lands) - it is the reset of the kite
        if (AffV(c, WAF_FEAR))
        {
            // WAF_FEAR: "no interrupt in reach" never held next to a warrior / DK (0 Fears in 95 duels). Fear once its free
            // break is gone (Berserker Rage / Lichborne ready: Howl of Terror baits it, a 1.5 s cast would be wasted);
            // a ready kick gets the fake cast first.
            bool freeBreak = false;
            if (onMe)
                for (uint32 id : {uint32(A_BERSERKER_RAGE), uint32(A_LICHBORNE)})
                    if (onMe->HasSpell(id) && onMe->GetSpellCooldownDelay(id) == 0)
                        freeBreak = true;
            if (onMe && !freeBreak && !FearImmune(onMe) && !Controlled(onMe) && !InBreakableCc(onMe) && !AffNoTarget(onMe) &&
                !(vdots && onMe->HasAura(A_CLOAK)) &&
                c.now - lm.fearMs > 2000 && BtPvp::DrAllows(onMe, Rank(c, L_FEAR)) && Hp(onMe) > 20.0f && Rank(c, L_FEAR) &&
                Ready(c, Rank(c, L_FEAR)))
            {
                if (!AffKickOk(c, CastMsOf(c, L_FEAR), true))
                {
                    if (AffBait(c, onMe))
                        return true;
                }
                else if (Cast(c, onMe, L_FEAR, "fear (melee on us)"))
                {
                    lm.fearMs = c.now;
                    return true;
                }
            }
        }
        else if (onMe && !FearImmune(onMe) && !Controlled(onMe) && !InBreakableCc(onMe) && c.now - lm.fearMs > 2000 &&
            BtPvp::DrAllows(onMe, Rank(c, L_FEAR)) &&
            // (warlock.r2 LR2_HEALFEAR: no cast Fear into a ready Berserker Rage / Lichborne - 2.3 Fears on the warrior per
            // match met 2.3 Berserker Rages; Howl of Terror baits it)
            !(LockR2(c, LR2_HEALFEAR) && LockFreeBreak(onMe, Pm(c, PRM_WARLOCK_WOTF) > 0.5f)) &&
            (!InterruptThreat(c, CastMsOf(c, L_FEAR) + 200) ||
             (LockKickFree(c) && !LockFreeBreak(onMe, Pm(c, PRM_WARLOCK_WOTF) > 0.5f) && !AffNoTarget(onMe) && !onMe->HasAura(A_CLOAK))) &&
            (Rooted(onMe) || Hp(onMe) > 20.0f) && Cast(c, onMe, L_FEAR, "fear (melee on us)"))
        {
            lm.fearMs = c.now;
            return true;
        }
        // warlock.r3 LR3_PEEL / LR3_FEAR: our healer's melee, the enemy healer's heal in the kill window, Howl on two
        bool const r3fear = LockR3(c, LR3_FEAR), r3peel = LockR3(c, LR3_PEEL);
        if ((r3fear || r3peel) && c.enemies.size() >= 2)
        {
            Player* heal = c.healer && c.healer != bot ? c.healer : nullptr;
            Player* onHeal = heal ? MeleeOn(c, heal, 6.0f) : nullptr;
            // warlock.r3 LR3_PEELANY (night 2026-11-28: the Shadow priest died in 2 of 3 matches under a melee train and no
            // peel ever came - every peel here looked at the healer only): no melee on our healer -> the teammate with a
            // melee on it and the lowest HP is the one we peel
            if (!onHeal && LockR3(c, LR3_PEELANY))
                for (Player* a : c.allies)
                {
                    if (a == bot || a == heal || !a->IsAlive())
                        continue;
                    Player* m = MeleeOn(c, a, 6.0f);
                    if (m && (!onHeal || Hp(a) < Hp(heal)))
                    {
                        heal = a;
                        onHeal = m;
                    }
                }
            uint32 const coil = Rank(c, L_COIL), fear = Rank(c, L_FEAR);
            if (onHeal && onHeal != onMe && !Controlled(onHeal) && !InBreakableCc(onHeal) && !DamageImmune(onHeal) &&
                !AffNoTarget(onHeal) && !onHeal->HasAura(A_CLOAK) && Los(bot, onHeal))
            {
                // Death Coil: 3 s, damage does not break it, instant - the first peel
                if (r3peel && coil && Hp(heal) < 50.0f && Dist(bot, onHeal) <= 29.0f && BtPvp::DrAllows(onHeal, coil) &&
                    Cast(c, onHeal, L_COIL, "death coil (peel our healer)"))
                    return true;
                // Fear: a peel, a dotted melee too (the second it buys is the point); not into a free break
                SpellInfo const* fsi = fear ? sSpellMgr->GetSpellInfo(fear) : nullptr;
                if (r3fear && fsi && Hp(heal) < 60.0f && Ready(c, fear) && c.now - lm.fearMs > 2000 && !FearImmune(onHeal) &&
                    !LockFreeBreak(onHeal, Pm(c, PRM_WARLOCK_WOTF) > 0.5f) && BtPvp::DrAllows(onHeal, fear) && Dist(bot, onHeal) < fsi->GetMaxRange(false, bot) - 1.0f &&
                    (MageCastOk(c, CastMsOf(c, L_FEAR)) || !KickThreat(c, CastMsOf(c, L_FEAR) + 200)))
                {
                    if (MovingNow(bot) && c.s->moving)
                        StopMove(c);
                    if (Cast(c, onHeal, L_FEAR, "fear (melee on our healer)"))
                    {
                        lm.fearMs = c.now;
                        return true;
                    }
                }
            }
            // Death Coil on the enemy healer that casts a heal while our kill target is low
            Player* const kill = c.co && c.co->kill ? ObjectAccessor::FindPlayer(c.co->kill) : tgt;
            if (r3peel && coil && kill && Hp(kill) < 30.0f && Ready(c, coil))
                for (Player* e : c.enemies)
                {
                    if (e == kill || !IsHealerP(e) || Controlled(e) || InBreakableCc(e) || DamageImmune(e) || AffNoTarget(e) ||
                        e->HasAura(A_CLOAK) || Dist(bot, e) > 29.0f || !Los(bot, e) || !BtPvp::DrAllows(e, coil))
                        continue;
                    Spell* hs = e->GetCurrentSpell(CURRENT_GENERIC_SPELL);
                    if (!hs)
                        hs = e->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
                    if (hs && hs->GetSpellInfo()->IsPositive() && Cast(c, e, L_COIL, "death coil (enemy healer, kill window)"))
                        return true;
                }
            // Howl of Terror on two free enemies in reach (the melee-only count above needs a melee)
            if (r3peel && Rank(c, L_HOWL) && Ready(c, Rank(c, L_HOWL)) && InstantNow(c, L_HOWL))
            {
                int n = 0;
                for (Player* e : c.enemies)
                    if (Dist(bot, e) <= 9.5f && !Controlled(e) && !InBreakableCc(e) && !FearImmune(e) && !LockFreeBreak(e, Pm(c, PRM_WARLOCK_WOTF) > 0.5f) &&
                        BtPvp::DrAllows(e, Rank(c, L_HOWL)) && !e->HasAura(A_AMS) && !e->HasAura(A_CLOAK))
                        ++n;
                if (n >= 2 && Cast(c, bot, L_HOWL, "howl of terror (two in reach)"))
                {
                    lm.fearMs = c.now;
                    return true;
                }
            }
        }
        // Fear the enemy healer in a team fight while the kill target is low
        // (warlock.r3 LR3_FEAR: only a clean healer - no DoT on it - at full DR, not in a reflect / AMS / Cloak; the window
        // also opens below 70% while it casts a heal)
        if (c.enemies.size() >= 2 && tgt && Hp(tgt) < (r3fear ? 70.0f : 50.0f) && c.now - lm.fearMs > 2000)
            for (Player* e : c.enemies)
            {
                if (r3fear)
                {
                    if (BtPvp::HasDamageOverTime(e) || !LockDrFull(e, Rank(c, L_FEAR)) || Controlled(e) || AffNoTarget(e) ||
                        e->HasAura(A_CLOAK) || DamageImmune(e))
                        continue;
                    if (Hp(tgt) >= 50.0f)
                    {
                        Spell* hs = e->GetCurrentSpell(CURRENT_GENERIC_SPELL);
                        if (!hs)
                            hs = e->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
                        if (!hs || !hs->GetSpellInfo()->IsPositive())
                            continue;
                    }
                }
                if (e != tgt && IsHealerP(e) && !FearImmune(e) && !InBreakableCc(e) && BtPvp::DrAllows(e, Rank(c, L_FEAR)) &&
                    MageCastOk(c, CastMsOf(c, L_FEAR)) && Cast(c, e, L_FEAR, "fear healer (kill window)"))
                {
                    lm.fearMs = c.now;
                    return true;
                }
            }
        // warlock.r2 LR2_HEALFEAR: the enemy healer that is not the kill target is feared whenever the cast is safe (no melee
        // arrives during it and no kick reaches it, or the fake cast was shown) and the fear DR allows. Affliction puts
        // Unstable Affliction on it first (a dispel of the Fear then costs the dispeller).
        if (LockR2(c, LR2_HEALFEAR) && c.enemies.size() >= 2 && !c.world && !bot->duel && c.now - lm.fearMs > 2000 && Rank(c, L_FEAR) &&
            Ready(c, Rank(c, L_FEAR)) && !Casting(bot))
        {
            SpellInfo const* fsi = sSpellMgr->GetSpellInfo(Rank(c, L_FEAR));
            float const fr = fsi ? fsi->GetMaxRange(false, bot) - 1.0f : 19.0f;
            for (Player* e : c.enemies)
            {
                if (e == tgt || !IsHealerP(e) || FearImmune(e) || InBreakableCc(e) || Controlled(e) || DamageImmune(e) ||
                    AffNoTarget(e) || e->HasAura(A_CLOAK) || !BtPvp::DrAllows(e, Rank(c, L_FEAR)) || !Los(bot, e))
                    continue;
                // (warlock.r3 LR3_FEAR: a clean healer at full DR only)
                if (r3fear && (BtPvp::HasDamageOverTime(e) || !LockDrFull(e, Rank(c, L_FEAR))))
                    continue;
                float const de = Dist(bot, e);
                uint32 const ua = LockR3Clean(c, e) || r3fear ? 0u : Rank(c, L_UA);
                auto safe = [&](uint32 ms) { return MageCastOk(c, ms) || LockKickFree(c) || !KickThreat(c, ms + 200); };
                // (R2i: the run of the kite is stopped first - a cast started on the move was cancelled at once: 16.6 UA
                // started and 9.1 cancelled per match in the first run; and UA goes on it at most every 8 s)
                bool const uaNow = ua && !e->HasAura(ua, bot->GetGUID()) && de < 34.0f && Ready(c, ua) && safe(CastMsOf(c, L_UA)) &&
                                   c.now - lm.healUaMs > 8000;
                bool const fearNow = de < fr && safe(CastMsOf(c, L_FEAR));
                if ((uaNow || fearNow) && MovingNow(bot) && c.s->moving)
                    StopMove(c);
                if (uaNow && Cast(c, e, L_UA, "unstable affliction (healer, before the fear)"))
                {
                    lm.healUaMs = c.now;
                    lm.winTgt = e->GetGUID().GetRawValue();
                    lm.winCastMs = c.now;
                    return true;
                }
                if (fearNow && !TeamLockOwns(c) && !TremorNear(c, e) && Cast(c, e, L_FEAR, "fear healer"))
                {
                    lm.fearMs = c.now;
                    lm.winTgt = e->GetGUID().GetRawValue();
                    lm.winCastMs = c.now;
                    return true;
                }
            }
        }

        // demon dead: Fel Domination (no GCD) + the fast summon, when no melee reaches us during the short cast
        if (LockResummon(c))
            return true;
        // Soul Link back up (a new demon after the old one died / the duel prep): before Life Tap, under a melee too
        if (LockSoulLink(c, "soul link"))
            return true;
        // Life Tap: mana low and health to spare (not right under a melee unless very low on mana)
        // (warlock.r3 LR3_TAP: only when the health left covers the pressure on us; a top-up to 80% in a lull)
        if (LockR3(c, LR3_TAP))
        {
            if (((mana < 30.0f && (!onMe || mana < 10.0f)) || (mana < 70.0f && attackers == 0 && !MeleeOn(c, bot, 15.0f) && hp > 75.0f && !LockR3InstantDue(c))) &&
                LockR3TapSafe(c, attackers) && Cast(c, bot, L_LIFETAP, attackers ? "life tap (safe)" : "life tap (lull)"))
                return true;
        }
        else if (mana < 30.0f && hp > 55.0f && (!onMe || mana < 10.0f) && Cast(c, bot, L_LIFETAP, "life tap"))
            return true;
        // healthstone: make one when we have none and nothing is near (3 s cast)
        if (!onMe && MeleeEta(c) > 6.0f && !InterruptThreat(c, 3500) && hp > 50.0f && c.now - lm.tapMs > 20000 &&
            !FindHealItem(bot) && Rank(c, L_HSCREATE))
        {
            lm.tapMs = c.now;
            if (Cast(c, bot, L_HSCREATE, "create healthstone"))
                return true;
        }
        // Drain Life when low and nothing reaches us - with our Corruption ticking (casters35 Affliction vs Shadow priest: 11
        // Drain Lifes per duel and 2 Corruptions, the DoTs fell off while we channelled - 0-16 vs old 10-6)
        if (hp < 45.0f && tgt && (hp < 30.0f || !Rank(c, L_CORR) || tgt->HasAura(Rank(c, L_CORR), bot->GetGUID())) && !InBreakableCc(tgt) && !DamageImmune(tgt) && MageCastOk(c, 3000) && Cast(c, tgt, L_DRAINLIFE, "drain life"))
            return true;
        // armor
        uint32 fa = Rank(c, L_FELARMOR), da = Rank(c, L_DEMONARMOR);
        if (!onMe && !(fa && bot->HasAura(fa)) && !(da && bot->HasAura(da)) &&
            (Cast(c, bot, L_FELARMOR, "fel armor") || Cast(c, bot, L_DEMONARMOR, "demon armor")))
            return true;
        return false;
    }

    // fake cast of the other school while an interrupt is ready in reach
    bool LockBait(Ctx& c, Unit* t, uint32 bait)
    {
        LockMem& lm = LockOf(c);
        if (c.now - lm.baitMs < 5000 || !InterruptThreat(c, 1500) || MeleeEta(c) < 1.5f)
            return false;
        if (Cast(c, t, bait, "bait cast (fake cast)"))
        {
            lm.baitMs = c.now;
            return true;
        }
        return false;
    }

    // a cast-time spell when it can finish (walks into range first)
    bool LockCast(Ctx& c, Unit* t, uint32 first, char const* what)
    {
        // (LR_KICK: standing under the melee with the fake cast shown, a ready kick does not hold the cast)
        if (!Rank(c, first) || !Ready(c, Rank(c, first)) ||
            (!MageCastOk(c, CastMsOf(c, first)) && !(g_castUnderMelee && LockKickFree(c)) &&
             !(g_lockStunWinMs > 0 && int32(CastMsOf(c, first)) <= g_lockStunWinMs)))
            return false;
        if (MageToRange(c, t, first))
            return true;
        return Cast(c, t, first, what);
    }

    // ------------------------------------------------------------------------------------------------
    // Fear window (owner, live12: an Affliction bot feared Red and then did nothing until the fear ended). The ranged
    // layer drops a target in our breakable CC (DamageTarget), so a feared lone enemy left the warlock with no target:
    // no damage, no setup, no movement for the whole fear. A real warlock uses its Fear: DoTs and setup casts whose damage
    // the fear can take, distance from a melee, a long cast timed to land as the fear ends, and a low target is killed
    // through it. Fear in 3.3.5 breaks after a damage pool (AuraEffect amount of the fear, ~1/4.75 of a level-80
    // warrior's base health); our DoT ticks drain it, so the window's real end is min(duration, pool / our DoT dps).
    // ------------------------------------------------------------------------------------------------
    struct FearWin
    {
        Player* t = nullptr;
        int32 leftMs = 0;   // fear duration left
        int32 budget = 0;   // damage the fear still takes
        int32 endMs = 0;    // expected end: duration or our DoTs breaking it
    };

    // damage per second of our periodic effects on t (before mitigation)
    float LockDotDps(Ctx& c, Unit* t)
    {
        float dps = 0.0f;
        for (AuraType at : {SPELL_AURA_PERIODIC_DAMAGE, SPELL_AURA_PERIODIC_LEECH})
            for (AuraEffect const* eff : t->GetAuraEffectsByType(at))
                if (eff->GetCasterGUID() == c.bot->GetGUID() && eff->GetAmplitude() > 0)
                    dps += float(std::max<int32>(0, eff->GetAmount())) * 1000.0f / float(eff->GetAmplitude());
        return dps;
    }

    // direct damage of one cast of `first` on t (spell power included, before resilience / crit)
    float LockEstHit(Ctx& c, Unit* t, uint32 first)
    {
        uint32 id = Rank(c, first);
        SpellInfo const* si = id ? sSpellMgr->GetSpellInfo(id) : nullptr;
        if (!si)
            return 0.0f;
        float sum = 0.0f;
        for (uint8 i = 0; i < MAX_SPELL_EFFECTS; ++i)
            if (si->Effects[i].Effect == SPELL_EFFECT_SCHOOL_DAMAGE)
                sum += float(c.bot->SpellDamageBonusDone(t, si, uint32(std::max<int32>(0, si->Effects[i].CalcValue(c.bot))),
                                                         SPELL_DIRECT_DAMAGE, i));
        return sum;
    }

    // ms from the cast start until `first` hits t (cast time + flight)
    uint32 LockLandMs(Ctx& c, Unit* t, uint32 first)
    {
        uint32 id = Rank(c, first);
        SpellInfo const* si = id ? sSpellMgr->GetSpellInfo(id) : nullptr;
        uint32 ms = CastMsOf(c, first);
        if (si && si->Speed > 0.0f)
            ms += uint32(Dist(c.bot, t) / si->Speed * 1000.0f);
        return ms;
    }

    // Our Fear / Howl of Terror on the enemy while the layer has no damage target (tgt null: every enemy is in CC or
    // immune). 1v1, or the kill target in a team fight; not when someone else's breakable CC is on it too.
    bool LockFearWindowOf(Ctx& c, Player* tgt, FearWin& w)
    {
        if (tgt || Pm(c, PRM_LOCK_FEAR_WINDOW) < 0.5f)
            return false;
        Player* bot = c.bot;
        Player* kill = c.co->kill ? ObjectAccessor::FindPlayer(c.co->kill) : nullptr;
        for (Player* e : c.enemies)
        {
            if ((c.enemies.size() > 1 && e != kill) || !e->IsAlive() || DamageImmune(e))
                continue;
            AuraEffect const* fear = nullptr;
            for (AuraEffect const* eff : e->GetAuraEffectsByType(SPELL_AURA_MOD_FEAR))
                if (eff->GetCasterGUID() == bot->GetGUID())
                {
                    fear = eff;
                    break;
                }
            if (!fear)
                continue;
            bool other = false;
            for (auto const& kv : e->GetAppliedAuras())
            {
                Aura const* a = kv.second->GetBase();
                if (kv.second->IsPositive() || a->GetCasterGUID() == bot->GetGUID())
                    continue;
                SpellInfo const* si = a->GetSpellInfo();
                if (BtPvp::BreaksOnDamage(si) && (BtPvp::IsCcSpell(si) || si->HasAura(SPELL_AURA_MOD_CONFUSE)))
                    other = true;
            }
            if (other)
                continue;
            SpellInfo const* fsi = fear->GetSpellInfo();
            w.t = e;
            w.leftMs = fear->GetBase()->GetDuration();
            if (fsi->AuraInterruptFlags & AURA_INTERRUPT_FLAG_TAKE_DAMAGE)
                w.budget = 0;
            else if (!fsi->ProcFlags)
                w.budget = 1000000;  // no damage pool: damage does not break it
            else
                w.budget = std::max<int32>(0, fear->GetAmount());
            float dps = LockDotDps(c, e) * 1.2f;  // ticks land in steps, crits
            int32 breakMs = dps > 1.0f ? int32(float(w.budget) * 1000.0f / dps) : w.leftMs;
            w.endMs = std::min(w.leftMs, breakMs);
            return true;
        }
        return false;
    }

    struct LockFearPlan
    {
        bool (*Setup)(Ctx& c, Unit* t, FearWin const& w);           // DoTs / setup casts for the window
        uint32 nukes[2];                                            // timed hit: the first one ready
        bool (*Rotation)(Ctx& c, Unit* t, float mana, bool moving);  // kill through the fear
    };

    // the layer's "target in our cc" cancel keeps a cast the fear window started on its target
    bool LockKeepCcCast(Ctx& c, Unit* t)
    {
        LockMem& lm = LockOf(c);
        return lm.winTgt == t->GetGUID().GetRawValue() && c.now - lm.winCastMs < 5000;
    }

    // a hostile spell may go at t: not in our breakable CC, unless the fear window kills through it
    bool LockNoHit(Ctx& c, Unit* t) { return InBreakableCc(t) && !LockOf(c).hitThrough; }

    bool LockFearWindow(Ctx& c, FearWin const& w, float mana, LockFearPlan const& pl)
    {
        Player* bot = c.bot;
        Player* t = w.t;
        LockMem& lm = LockOf(c);
        if (CastingNow(bot) || bot->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
            return true;
        auto mark = [&]() {
            lm.winTgt = t->GetGUID().GetRawValue();
            lm.winCastMs = c.now;
        };
        float d = Dist(bot, t);
        if (d > 34.0f || !Los(bot, t))
        {
            MoveTo(c, t->GetPositionX(), t->GetPositionY(), t->GetPositionZ(), "fear window: to range");
            return true;
        }
        // a low target dies through the fear (the hit breaks it anyway at the end)
        uint32 nuke = 0;
        for (uint32 n : pl.nukes)
            if (n && Rank(c, n) && Ready(c, Rank(c, n)))
            {
                nuke = n;
                break;
            }
        float hitDmg = nuke ? LockEstHit(c, t, nuke) : 0.0f;
        if (Hp(t) < Pm(c, PRM_CC_FINISH_HP) || (hitDmg > 0.0f && float(t->GetHealth()) < hitDmg * 0.9f))
        {
            lm.hitThrough = true;
            bool r = pl.Rotation(c, t, mana, false);
            lm.hitThrough = false;
            if (r)
            {
                mark();
                Act(c, "fear window: kill through");
                return true;
            }
        }
        // warlock.r1 LR_CHAIN: Fear is cast inside our own control on the target, to land as it ends. A Death Coil (3 s) is
        // one global cooldown + the Fear cast; in a Howl of Terror the first DoT goes on, then the Fear starts once no
        // further global cooldown fits before the expected end. Not into a ready Berserker Rage / Lichborne, not with the
        // fear DR used up (DrAllows: full or half duration only).
        if (LockR1(c, LR_CHAIN) && Rank(c, L_FEAR) && Ready(c, Rank(c, L_FEAR)) && !FearImmune(t) && !LockFreeBreak(t, Pm(c, PRM_WARLOCK_WOTF) > 0.5f) &&
            !AffNoTarget(t) && !t->HasAura(A_CLOAK) && Hp(t) > 20.0f && BtPvp::DrAllows(t, Rank(c, L_FEAR)) &&
            c.now - lm.fearMs > 2000)
        {
            int32 const fearCast = int32(CastMsOf(c, L_FEAR));
            if (w.endMs <= fearCast + 1500 && (w.leftMs + 300 >= fearCast || MageCastOk(c, uint32(fearCast))))
            {
                if (MovingNow(bot) && c.s->moving)
                    StopMove(c);
                if (Cast(c, t, L_FEAR, "fear (chained into our control)"))
                {
                    lm.fearMs = c.now;
                    mark();
                    return true;
                }
            }
        }
        bool melee = IsMeleeP(t);
        // WAF_DOTS: the window is for the DoTs first - Corruption, the curse, Unstable Affliction, Haunt - and only then for
        // distance / a bandage. Before: Howl of Terror on a rogue at 98% -> "make distance" -> bandage, first Corruption
        // 4.4 s later after the fear had ended, 0.2 UA per duel; the un-dotted rogue Vanished into a second Cheap Shot.
        if (AffV(c, WAF_DOTS) && !AffNoTarget(t) && !t->HasAura(A_CLOAK))
        {
            if (Rank(c, L_CORR) && !t->HasAura(Rank(c, L_CORR), bot->GetGUID()) && Cast(c, t, L_CORR, "corruption (cc window, dots first)"))
            {
                mark();
                return true;
            }
            if (!HasOurCurse(c, t) && Cast(c, t, AffStealthClass(t) || !Rank(c, L_COEX) || (LockR2(c, LR2_NOEXH) && LockTeamFight(c)) ? L_COA : L_COEX, "curse (cc window, dots first)"))
            {
                mark();
                return true;
            }
            uint32 const ua = Rank(c, L_UA);
            if (ua && !t->HasAura(ua, bot->GetGUID()) && w.leftMs > int32(CastMsOf(c, L_UA)) + 300 && Ready(c, ua))
            {
                if (MovingNow(bot) && c.s->moving)
                    StopMove(c);
                if (Cast(c, t, L_UA, "unstable affliction (cc window, dots first)"))
                {
                    mark();
                    return true;
                }
            }
            if (Rank(c, L_HAUNT) && Ready(c, Rank(c, L_HAUNT)) && w.leftMs > int32(CastMsOf(c, L_HAUNT)) + 300)
            {
                if (MovingNow(bot) && c.s->moving)
                    StopMove(c);
                if (Cast(c, t, L_HAUNT, "haunt (cc window, dots first)"))
                {
                    mark();
                    return true;
                }
            }
        }
        // WAF_WINDOW: the instants and the circle first and on the way (they came only after the run to 14 yd); a control
        // that damage does not break (Death Coil) takes the whole rotation; no run into Intercept / Death Grip range
        bool const vwin = AffV(c, WAF_WINDOW);
        bool const stay = vwin && melee && AffGapSoon(t, uint32(std::max<int32>(0, w.endMs)) + 2000);
        if (vwin && !AffNoTarget(t))
        {
            if (w.budget >= 1000000)
            {
                lm.hitThrough = true;
                bool r = pl.Rotation(c, t, mana, false);
                lm.hitThrough = false;
                if (r)
                {
                    mark();
                    return true;
                }
            }
            else if (!(melee && Hp(bot) < 40.0f))
            {
                if (Rank(c, L_CORR) && !t->HasAura(Rank(c, L_CORR), bot->GetGUID()) && Cast(c, t, L_CORR, "corruption (fear window)"))
                {
                    mark();
                    return true;
                }
                if (AffV(c, WAF_STAND) && !HasOurCurse(c, t) && Cast(c, t, L_COA, "curse of agony (fear window)"))
                {
                    mark();
                    return true;
                }
            }
            if (AffV(c, WAF_CIRCLE) && Rank(c, L_DCSUM) && !bot->HasAura(LA_DCIRCLE) && d > 6.0f &&
                Cast(c, bot, L_DCSUM, "demonic circle: summon (fear window)"))
                return true;
        }
        // a melee: the snare curse first (no damage), then distance while the fear lasts
        if (melee && !HasOurCurse(c, t) && Rank(c, L_COEX) && !t->HasAura(A_HOF) && !(LockR2(c, LR2_NOEXH) && LockTeamFight(c)) &&
            Cast(c, t, L_COEX, "curse of exhaustion (fear window)"))
            return true;
        if (melee && !stay && d < 14.0f && w.endMs > 1000 && !Rooted(bot))
        {
            float x, y, z;
            if (AwayPoint(c, t, 8.0f, c.healer && c.healer != bot ? c.healer : nullptr, x, y, z))
            {
                MoveTo(c, x, y, z, "fear window: make distance");
                return true;
            }
        }
        if (MovingNow(bot) && c.s->moving)
            StopMove(c);
        // DoTs / setup the fear can take (hurt with a melee feared: keep the fear clean, the hit at its end only)
        if (!(melee && Hp(bot) < 40.0f) && pl.Setup(c, t, w))
        {
            mark();
            return true;
        }
        // the big hit timed to land as the fear ends
        if (nuke && w.endMs <= int32(LockLandMs(c, t, nuke)) + 300 && LockCast(c, t, nuke, "fear window: timed hit"))
        {
            mark();
            return true;
        }
        // free time: mana for later
        if (mana < 70.0f && Hp(bot) > 60.0f && w.endMs > 1600 && Cast(c, bot, L_LIFETAP, "life tap (fear window)"))
            return true;
        return false;
    }

    // ------------------------------------------------------------------------------------------------
    // Affliction
    // ------------------------------------------------------------------------------------------------
    Kit const KIT_WARLOCK_AFF = MakeWarlockKit();
    LockFlavor const FLAVOR_AFF = {SPELL_SCHOOL_MASK_SHADOW, L_IMMO};

    // WAF_STAND cast gate: the old one (melee arrives after the cast, no kick in reach), or under the melee with AffKickOk
    // warlock.ua_first: an enemy that can dispel magic off its teammates (priest, paladin) is alive
    bool AffEnemyDispeller(Ctx& c)
    {
        for (Player* e : c.enemies)
            if (e->IsAlive() && (e->getClass() == CLASS_PALADIN || (e->getClass() == CLASS_PRIEST && !(uint32(Pm(c, PRM_WARLOCK_UA_FIRST)) & 4))))
                return true;  // (bit 4: a paladin only - q41+q44: +17 of 55 vs Ret/DK/RSham, -3.8 pts vs the Disc teams)
        return false;
    }

    bool AffCast(Ctx& c, Unit* t, uint32 first, char const* what, bool kickable)
    {
        if (!AffV(c, WAF_STAND))
            return LockCast(c, t, first, what);
        if (!Rank(c, first) || !Ready(c, Rank(c, first)))
            return false;
        uint32 const ms = CastMsOf(c, first);
        if (!MageCastOk(c, ms) && !AffKickOk(c, ms, kickable))
            return false;
        if (MageToRange(c, t, first))
            return true;
        return Cast(c, t, first, what);
    }

    // WAF_SUCC: our Succubus is about to seduce t (a melee without a DoT on it): the DoTs wait for it, at most 3 s per 20 s
    bool AffSeduceComing(Ctx& c, Player* t)
    {
        if (!AffV(c, WAF_SUCC) || !IsMeleeP(t))
            return false;
        Pet* pet = c.bot->GetPet();
        if (!pet || !pet->IsAlive() || pet->GetEntry() != PET_SUCCUBUS || !pet->HasSpell(L_SEDUCTION) ||
            pet->HasUnitState(UNIT_STATE_CONTROLLED))
            return false;
        bool casting = false;
        if (Spell* ps = pet->GetCurrentSpell(CURRENT_GENERIC_SPELL))
            casting = ps->GetSpellInfo()->Id == L_SEDUCTION && ps->m_targets.GetUnitTarget() == t;
        if (!casting && (pet->HasSpellCooldown(L_SEDUCTION) || BtPvp::HasDamageOverTime(t) || FearImmune(t) || AffNoTarget(t) ||
                         Controlled(t) || !BtPvp::DrAllows(t, L_SEDUCTION) || pet->GetDistance(t) > 28.0f ||
                         !pet->IsWithinLOSInMap(t)))
            return false;
        LockMem& lm = LockOf(c);
        if (!lm.sedHoldMs || c.now - lm.sedHoldMs > 20000)
            lm.sedHoldMs = c.now;
        return c.now - lm.sedHoldMs < 3000;
    }

    // WAF_SUCC: the enemy is in our Succubus' Seduction - the circle, then UA (its first tick comes 3 s after it lands),
    // Corruption and Curse of Agony; the first tick ends the Seduction. false = nothing to cast (the layer's cc window
    // makes distance / bandages).
    bool AffSeduceWindow(Ctx& c)
    {
        if (!AffV(c, WAF_SUCC))
            return false;
        Player* bot = c.bot;
        Pet* pet = bot->GetPet();
        if (!pet || !pet->IsAlive())
            return false;
        Player* kill = c.co->kill ? ObjectAccessor::FindPlayer(c.co->kill) : nullptr;
        Player* st = nullptr;
        for (Player* e : c.enemies)
            if ((c.enemies.size() == 1 || e == kill) && e->HasAura(L_SEDUCTION, pet->GetGUID()))
                st = e;
        if (!st || Dist(bot, st) > 34.0f || !Los(bot, st))
            return false;
        LockMem& lm = LockOf(c);
        // the layer's "target in our cc" cancel keeps these casts (LockKeepCcCast)
        lm.winTgt = st->GetGUID().GetRawValue();
        lm.winCastMs = c.now;
        if (CastingNow(bot) || bot->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
            return true;
        if (AffV(c, WAF_CIRCLE) && !AffV(c, WAF_DOTS) && Rank(c, L_DCSUM) && !bot->HasAura(LA_DCIRCLE) &&
            Cast(c, bot, L_DCSUM, "demonic circle: summon (seduction)"))
            return true;
        uint32 const ua = Rank(c, L_UA);
        if (ua && !st->HasAura(ua, bot->GetGUID()) && LockCast(c, st, L_UA, "unstable affliction (seduction)"))
            return true;
        if (Rank(c, L_CORR) && !st->HasAura(Rank(c, L_CORR), bot->GetGUID()) && Cast(c, st, L_CORR, "corruption (seduction)"))
            return true;
        uint32 const coa = Rank(c, L_COA);
        if (coa && !st->HasAura(coa, bot->GetGUID()) && Cast(c, st, L_COA, "curse of agony (seduction)"))
            return true;
        return false;
    }

    // warlock.fable_variant rotation (any bit set; each rule checks its own bit)
    bool AffRotationV(Ctx& c, Unit* t, float mana, bool moving)
    {
        Player* bot = c.bot;
        LockMem& lm = LockOf(c);
        ObjectGuid const me = bot->GetGUID();
        Player* tp = t->ToPlayer();
        Player* m = MeleeOn(c, bot, 13.0f);
        // the layer wants to run (Kite) but running wins nothing: stand, cast, hold the position between casts
        bool const stand = moving && AffStandNow(c, m);
        bool const mayCast = !moving || stand;
        bool const sustain = AffV(c, WAF_SUSTAIN);
        float const hp = Hp(bot);
        auto hold = [&]()
        {
            if (!stand)
                return false;
            if (MovingNow(bot) && c.s->moving)
                StopMove(c);
            return true;
        };

        // WAF_REFLECT: Spell Reflection - Curse of Weakness takes the charge (on us it costs nothing); Anti-Magic Shell -
        // nothing lands. The layer may run meanwhile.
        if (AffV(c, WAF_REFLECT) && AffNoTarget(t))
        {
            if (t->HasAura(A_SPELLREFLECT) && Cast(c, t, L_COW, "curse of weakness (into spell reflection)"))
                return true;
            if (mana < 70.0f && hp > 60.0f && Cast(c, bot, L_LIFETAP, "life tap (enemy immune)"))
                return true;
            return false;
        }
        // WAF_SUCC: the Seduction first, then the DoTs (a DoT on the target and she never casts it)
        if (tp && AffSeduceComing(c, tp))
        {
            if (!HasOurCurse(c, t) && Rank(c, L_COEX) && !t->HasAura(A_HOF) &&
                Cast(c, t, L_COEX, "curse of exhaustion (seduction first)"))
                return true;
            return false;
        }

        // warlock.ua_first bit 1: vs a magic dispeller Unstable Affliction goes on before the instant DoTs (a dispel of
        // Corruption / the curse / our Fear then costs him the 5 s silence)
        if (mayCast && (uint32(Pm(c, PRM_WARLOCK_UA_FIRST)) & 1) && AffEnemyDispeller(c))
        {
            uint32 const ua0 = Rank(c, L_UA);
            if (ua0 && !t->HasAura(ua0, me) && AffCast(c, t, L_UA, "unstable affliction (dispeller up)", false))
                return true;
        }
        // instants ---------------------------------------------------------------------------------
        if (bot->HasAura(LA_NIGHTFALL) && InstantNow(c, L_SB) && Cast(c, t, L_SB, "shadow bolt (nightfall)"))
            return true;
        if (AffV(c, WAF_STAND))
        {
            // we do not kite: Curse of Agony, not Curse of Exhaustion
            if (Rank(c, L_CORR) && !t->HasAura(Rank(c, L_CORR), me) && Cast(c, t, L_CORR, "corruption"))
                return true;
            if (!HasOurCurse(c, t) && Cast(c, t, L_COA, "curse of agony"))
                return true;
        }
        else if (LockDots(c, t, true, L_COA, "curse of agony"))
            return true;
        // (after the DoTs: the first smoke duels spent six utility GCDs before the first Corruption)
        if (sustain && tp && hp < 95.0f && (tp->getClass() == CLASS_DEATH_KNIGHT || tp->getClass() == CLASS_WARLOCK) &&
            Cast(c, bot, L_SWARD, "shadow ward"))
            return true;

        // casts --------------------------------------------------------------------------------------
        if (mayCast)
        {
            uint32 const ua = Rank(c, L_UA);
            if (ua && !t->HasAura(ua, me) && AffCast(c, t, L_UA, "unstable affliction", false))
                return true;
            if (AffCast(c, t, L_HAUNT, "haunt", false))
                return true;
            for (Player* e : c.enemies)
                if (e != t && !InBreakableCc(e) && !DamageImmune(e) && Dist(bot, e) < 35.0f && Los(bot, e) &&
                    !(c.co->ccPending == e->GetGUID() && c.now - c.co->ccPendingMs < 1500) &&
                    (((uint32(Pm(c, PRM_WARLOCK_UA_FIRST)) & 2) && ua && !e->HasAura(ua, me) && AffEnemyDispeller(c) &&
                      AffCast(c, e, L_UA, "unstable affliction (2nd, dispeller up)", false)) ||
                     LockDots(c, e, true, L_COA, "curse of agony (2nd)")))
                    return true;
            bool const corrOn = !Rank(c, L_CORR) || t->HasAura(Rank(c, L_CORR), me);
            bool const tMana = tp && tp->getPowerType() == POWER_MANA && tp->GetMaxPower(POWER_MANA) > 0;
            // the dry end: Life Tap further down when the enemy is dry too (it cannot burst us), then Drain Life again
            if (sustain && mana < 12.0f && hp > (tMana && ManaPct(tp) < 10.0f ? 25.0f : 45.0f) &&
                Cast(c, bot, L_LIFETAP, "life tap (dry)"))
                return true;
            // a kick ready in reach: the fake cast before the casts it is kept for
            if (AffV(c, WAF_STAND) && KickThreat(c, 1800) && AffBait(c, t))
                return true;
            // warlock.r2 LR2_DRAINMANA: team fight - the filler is Drain Mana on the enemy healer (3% of its mana per second,
            // Fel Concentration against the pushback) while our Corruption and UA run on the target and we are above 55% -
            // before Drain Life: 15% of the healer's mana per channel is worth more than our 5 ticks of health
            if (LockR2(c, LR2_DRAINMANA) && c.enemies.size() >= 2 && !bot->duel && hp >= 55.0f && corrOn && (!ua || t->HasAura(ua, me)) &&
                Rank(c, L_DRAINMANA) && Ready(c, Rank(c, L_DRAINMANA)))
                for (Player* e : c.enemies)
                {
                    if (!IsHealerP(e) || e->getPowerType() != POWER_MANA || ManaPct(e) < 8.0f || InBreakableCc(e) || DamageImmune(e) ||
                        AffNoTarget(e) || e->HasAura(A_CLOAK) || !Los(bot, e))
                        continue;
                    SpellInfo const* dsi = sSpellMgr->GetSpellInfo(Rank(c, L_DRAINMANA));
                    if (!dsi || Dist(bot, e) > dsi->GetMaxRange(false, bot) - 2.0f)
                        continue;
                    uint32 const dms = 1500;  // (a channel: the first tick is what a kick has to beat)
                    if (MageCastOk(c, dms) || LockKickFree(c) || !KickThreat(c, dms + 200))
                    {
                        if (MovingNow(bot) && c.s->moving)
                            StopMove(c);
                        if (Cast(c, e, L_DRAINMANA, "drain mana (enemy healer)"))
                            return true;
                    }
                }
            // Drain Life: the filler under a melee (guides: preferred filler), else when hurt
            bool const wantDrain = hp < (sustain && m ? 90.0f : 70.0f) && (hp < 30.0f || corrOn);
            if (wantDrain && AffCast(c, t, L_DRAINLIFE, "drain life", true))
                return true;
            // WAF_MANA: a lone healer with mana left - Drain Mana is the filler (its bar is what keeps it alive)
            if (AffV(c, WAF_MANA) && tMana && c.enemies.size() == 1 && IsHealerP(tp) && ManaPct(tp) > 8.0f && corrOn &&
                (!ua || t->HasAura(ua, me)) && hp >= 45.0f && AffCast(c, t, L_DRAINMANA, "drain mana", true))
                return true;
            if (AffCast(c, t, L_SB, "shadow bolt", true))
                return true;
            if (!AffV(c, WAF_STAND) && !MageCastOk(c, CastMsOf(c, L_SB)) && LockBait(c, t, FLAVOR_AFF.baitSpell))
                return true;
            // out of mana and no health to tap: the wand
            if (sustain && mana < 8.0f && !MovingNow(bot) && bot->HasSpell(L_SHOOT) && !SpellImmune(c, t) &&
                !bot->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL) && bot->CastSpell(t, L_SHOOT, false) == SPELL_CAST_OK)
            {
                Act(c, "wand (dry)");
                return true;
            }
        }
        // nothing to do on the move: dot the other enemies
        for (Player* e : c.enemies)
            if (e != t && !InBreakableCc(e) && !DamageImmune(e) && Dist(bot, e) < 35.0f && Los(bot, e) &&
                LockDots(c, e, true, L_COA, "curse of agony (2nd)"))
                return true;
        if (mana < 60.0f && hp > 70.0f && (!LockR3(c, LR3_TAP) || LockR3TapSafe(c, LockAttackers(c))) && Cast(c, bot, L_LIFETAP, "life tap (moving)"))
            return true;
        return hold();
    }

    bool AffRotation(Ctx& c, Unit* t, float mana, bool moving)
    {
        Player* bot = c.bot;
        if (!t || LockNoHit(c, t) || DamageImmune(t))
            return false;
        // WAF_DOTS: Cloak of Shadows - nothing lands for 5 s (the layer keeps moving / the cc window bandages)
        if (AffV(c, WAF_DOTS) && t->HasAura(A_CLOAK))
            return mana < 70.0f && Hp(bot) > 60.0f && Cast(c, bot, L_LIFETAP, "life tap (enemy cloaked)");
        if (AffV(c, WAF_ANY) || AffV(c, WAF_STAND))
            return AffRotationV(c, t, mana, moving);
        // Nightfall: instant Shadow Bolt
        if (bot->HasAura(LA_NIGHTFALL) && InstantNow(c, L_SB) && Cast(c, t, L_SB, "shadow bolt (nightfall)"))
            return true;
        if (LockDots(c, t, true, L_COA, "curse of agony"))
            return true;
        if (!moving)
        {
            // Unstable Affliction (dispel deterrent) and Haunt first, then Shadow Bolt
            uint32 ua = Rank(c, L_UA);
            if (ua && !t->HasAura(ua, bot->GetGUID()) && LockCast(c, t, L_UA, "unstable affliction"))
                return true;
            if (LockCast(c, t, L_HAUNT, "haunt"))
                return true;
            // the other enemies get Corruption / UA too while the target is dotted (team fights)
            for (Player* e : c.enemies)
                if (e != t && !InBreakableCc(e) && !DamageImmune(e) && Dist(bot, e) < 35.0f && Los(bot, e) &&
                    !(c.co->ccPending == e->GetGUID() && c.now - c.co->ccPendingMs < 1500) && LockDots(c, e, true, L_COA, "curse of agony (2nd)"))
                    return true;
            if (Hp(bot) < 70.0f && (Hp(bot) < 30.0f || !Rank(c, L_CORR) || t->HasAura(Rank(c, L_CORR), bot->GetGUID())) && LockCast(c, t, L_DRAINLIFE, "drain life"))
                return true;
            if (LockCast(c, t, L_SB, "shadow bolt"))
                return true;
            if (!MageCastOk(c, CastMsOf(c, L_SB)) && LockBait(c, t, FLAVOR_AFF.baitSpell))
                return true;
        }
        // nothing to do on the move: dot the other enemies
        for (Player* e : c.enemies)
            if (e != t && !InBreakableCc(e) && !DamageImmune(e) && Dist(bot, e) < 35.0f && Los(bot, e) &&
                LockDots(c, e, true, L_COA, "curse of agony (2nd)"))
                return true;
        if (mana < 60.0f && Hp(bot) > 70.0f && (!LockR3(c, LR3_TAP) || LockR3TapSafe(c, LockAttackers(c))) && Cast(c, bot, L_LIFETAP, "life tap (moving)"))
            return true;
        return false;
    }

    // fear window: Unstable Affliction (no hit at all, punishes the dispel), Corruption and the curse; hurt: Drain Life
    // into the end of the fear
    bool AffFearSetup(Ctx& c, Unit* t, FearWin const& w)
    {
        Player* bot = c.bot;
        if (Hp(bot) < 50.0f && w.endMs < 1500 && LockCast(c, t, L_DRAINLIFE, "drain life (fear window end)"))
            return true;
        uint32 ua = Rank(c, L_UA);
        if (ua && !t->HasAura(ua, bot->GetGUID()) && w.endMs > int32(CastMsOf(c, L_UA)) + 300 &&
            LockCast(c, t, L_UA, "unstable affliction (fear window)"))
            return true;
        return LockDots(c, t, true, L_COA, "curse of agony (fear window)");
    }

    LockFearPlan const PLAN_AFF = {&AffFearSetup, {L_HAUNT, L_SB}, &AffRotation};

    // warlock.r3 LR3_KITEDOT: an instant is due on some enemy in reach (the kite puts it out on the move)
    bool LockR3InstantDue(Ctx& c)
    {
        Player* bot = c.bot;
        ObjectGuid const me = bot->GetGUID();
        if (bot->HasAura(LA_NIGHTFALL) && InstantNow(c, L_SB))
            return true;
        uint32 const corr = Rank(c, L_CORR), coex = Rank(c, L_COEX);
        for (Player* e : c.enemies)
        {
            if (Dist(bot, e) > 34.0f || InBreakableCc(e) || DamageImmune(e) || e->HasAura(A_CLOAK) || AffNoTarget(e) || !Los(bot, e) ||
                (c.co && c.co->ccPending == e->GetGUID() && c.now - c.co->ccPendingMs < 1500))
                continue;
            if (LockR3Clean(c, e))
            {
                if (!HasOurCurse(c, e) && Rank(c, L_COT) && !LockCurseHeld(c, e))
                    return true;
                continue;
            }
            if (corr && !e->HasAura(corr, me))
                return true;
            if (!HasOurCurse(c, e) && !LockCurseHeld(c, e))
                return true;
            if (coex && !LockCurseHeld(c, e) && LockR3Chaser(c, e) && !e->HasAura(coex, me) &&
                (!AffStealthClass(e) || !corr || e->HasAura(corr, me)))
                return true;
        }
        return false;
    }

    // LR3_KITEDOT: our Shadow school is locked out (Kick / Pummel / Mind Freeze / Spell Lock: 4-6 s, the core puts every
    // spell of the school on cooldown - Corruption has no cooldown of its own). Standing under the melee then only costs
    // health (bench6 baseline vs rogue + Disc: 42 s per lost match at < 5 yd without a cast): kite until it ends.
    bool LockShadowLocked(Ctx& c)
    {
        uint32 const corr = Rank(c, L_CORR);
        return corr && c.bot->HasSpellCooldown(corr);
    }

    bool AffMaintain(Ctx& c, Player* tgt, Player* onMe, float mana)
    {
        if (LockReflexes(c, tgt, onMe, mana, FLAVOR_AFF))
            return true;
        if (AffSeduceWindow(c))
            return true;
        // WAF_TURRET: hold the position and cast under the melee (the layer would kite with the instants only)
        // (warlock.r3 LR3_KITEDOT: not while an instant is due - the layer kites and puts it out on the move)
        if (tgt && onMe && !LockNoHit(c, tgt) && !DamageImmune(tgt) && LockTurret(c) &&
            !(!Rooted(c.bot) && !Casting(c.bot) &&
              ((LockR3(c, LR3_KITEDOT) && LockR3InstantDue(c)) || (LockR3(c, LR3_KITEDOT | LR3_LOCKKITE) && LockShadowLocked(c)))))
        {
            Player* bot = c.bot;
            if (MovingNow(bot) && c.s->moving)
                StopMove(c);
            if (!Casting(bot))
            {
                // LR_KICK: its kick is ready and no fake cast was shown - the fake cast, the instants until it can go out
                bool const baitFirst = LockR1(c, LR_KICK) && KickThreat(c, 1700) && !LockKickFree(c);
                if (!baitFirst || !LockKickBait(c, tgt, FLAVOR_AFF.baitSpell))
                {
                    g_castUnderMelee = true;
                    AffRotation(c, tgt, mana, baitFirst);
                    g_castUnderMelee = false;
                }
            }
            return true;
        }
        FearWin w;
        return LockFearWindowOf(c, tgt, w) && LockFearWindow(c, w, mana, PLAN_AFF);
    }

    RangedSpec const SPEC_WARLOCK_AFF = {&KIT_WARLOCK_AFF, &AffRotation, nullptr, &AffMaintain, nullptr, nullptr, &LockKeepCcCast};
}  // namespace BrainImpl
