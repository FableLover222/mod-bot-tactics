/*
 * mod-bot-tactics - PvP brain: RANGED role layer (MM hunter today; the layer reads only the spec's Kit + hooks).
 *
 * Owns: threat picture (melee on us / on our healer), interrupt reflex, pre-emptive immunity vs gap closers,
 * cooldown reset rule, defensive, peel for the healer, self-peel while kiting (slows, trap, escape, freedom,
 * second-melee CC), the always-mobile model (kite and shoot instants on the move, stand only once the gap is open),
 * range / LOS / healer-LOS keeping, dead-zone step-out. The spec supplies its rotation (instants, on the move or
 * standing), its cast-time filler, its upkeep (aspects) and its attack mode (Auto Shot).
 */

#include "brain/CcWindow.h"

namespace BrainImpl
{
    struct RangedSpec
    {
        Kit const* kit;
        // instant rotation; moving = true while kiting (one instant per GCD, Cast turns to the target for one tick)
        bool (*Rotation)(Ctx& c, Unit* t, float mana, bool moving);
        // cast-time filler, only when nothing can reach / interrupt us
        bool (*Filler)(Ctx& c, Unit* t);
        // upkeep (aspects / buffs); returns true when it used the GCD
        bool (*Maintain)(Ctx& c, Player* tgt, Player* onMe, float mana);
        // attack mode on the damage target (Auto Shot / wand); nullptr = drop it
        void (*ArmAttack)(Ctx& c, Unit* t);
        // v115: spec reflexes run right after the interrupt reflex (defensives / purges / CC chains vs casters); optional
        bool (*Reflex)(Ctx& c, Player* tgt, Player* onMe, float mana) = nullptr;
        // optional: true = keep our cast on t although t is in our breakable CC (a warlock's hit timed to land as its
        // own Fear ends)
        bool (*KeepCcCast)(Ctx& c, Unit* t) = nullptr;
    };

    float ManaPct(Player* bot)
    {
        return bot->GetMaxPower(POWER_MANA) ? 100.0f * bot->GetPower(POWER_MANA) / bot->GetMaxPower(POWER_MANA) : 100.0f;
    }

    // hunter.r1 (Params.h; all three hunter specs; 0 = the rules before). Found in the replays of 11-15..18
    // (E:\WoW\build\FABLE_HUNTER_R1.md; per duel, MM hunter):
    //   HR_VIPER   the duel target is a healer: Viper Sting is the sting. One sting per hunter and target - 2.9 of 3.3
    //              Viper Stings per Disc duel were overwritten by our own Serpent Sting within 8 s (17 of 26 sting
    //              seconds), the priest won 108 of 112 with 25% mana left. Now: Viper Sting first, no Serpent Sting
    //              while it runs or is about to be ready, Chimera Shot late in it (it refreshes the sting and gives us
    //              60% of the drained mana) as long as Aimed / Arcane Shot fill the GCD.
    //   HR_SILENCE duel vs a healer below 60%: Silencing Shot waits for the heal (3.6 shots per Disc duel: 2.6 on Mind
    //              Blast, 0.6 on one of the 24 heals). CC casts and Mana Burn are always stopped.
    //   HR_FIEND   Freezing Arrow on a priest's Shadowfiend once it stands in melee (it gave the priest ~15% mana back).
    //   HR_DETFACE Deterrence parries / deflects only from the front (core: HasInArc). With a melee within 7 yd that
    //              we cannot outrun the hunter kept running: back turned in 2.2 of 2.4 s near a Feral (3.2 of 3.2 s
    //              near a rogue), 21% health lost inside Deterrence vs Feral. Now it stops and faces the melee.
    //   HR_READY   Readiness ("spacing tools down") not while Deterrence is still running and not above 70% health.
    //   HR_WCLIP   no Wing Clip over our own Wing Clip (Dash / Sprint keep the melee above the "slowed" speed, so it
    //              was re-cast every GCD: 4.7 of 5.6 per Feral duel, 2.6 of 3.7 per rogue duel).
    //   HR_ALLSPEC the role-layer bits of hunter.fable_variant (16 .. 8192: HF_NOWASTE .. HF_MELEE) act for Beast Mastery
    //              and Survival too - they were MM only (tab 1). BM / SV still hover and re-arm Auto Shot (BM vs Ret 2
    //              of 16, vs Assassination 4 of 16; SV vs Ret 0 of 16, vs Assassination 7 of 80, vs the three DKs 3
    //              of 48), the fights MM turned with these bits (Ret 3 -> 42 of 64). Set it per spec together with the
    //              bits: "hunter:0/hunter.fable_variant=16368,hunter.r1=127".
    enum : uint32 { HR_VIPER = 1, HR_SILENCE = 2, HR_FIEND = 4, HR_DETFACE = 8, HR_READY = 16, HR_WCLIP = 32, HR_ALLSPEC = 64 };
    inline bool HunterR1(Ctx& c, uint32 bit)
    {
        return c.bot->getClass() == CLASS_HUNTER && (uint32(Pm(c, PRM_HUNTER_R1)) & bit) != 0;
    }

    // hunter.r3 (Params.h, FABLE_R3.md; all three hunter specs; 0 = the rules before). Disc duels of 2026-11-22 (bench5,
    // 0 of 96 won over base / hunter.r1): the hunter stood 20-25 yd from the priest for the whole duel (44 of 44 s) -
    // inside the 30 yd of every Discipline spell, 11 yd inside its own 41 yd.
    //   H3_RANGE  1v1 vs a caster whose spells reach 30 yd: stand beyond that; when it comes within 31.5 yd step away
    //             (instants and Concussive Shot on the move) until the gap is 35 yd again.
    //   H3_FEIGN  Feign Death under a harmful cast at us: the core ends every enemy cast that targets the hunter (Mind
    //             Blast, Holy Fire, Mana Burn, a Penance channel). The hunter stands up in the same tick.
    //   H3_PS     Rapid Fire / the Readiness burst not into Pain Suppression (8 s, -40%).
    //   H3_MANA   a healer is the target: Aspect of the Viper from 30% mana (was 12%: below 30% for 10 of 44 s), Dragonhawk
    //             back at 60%.
    //   H3_SCREAM a priest with Psychic Scream ready comes within 12 yd: Scatter Shot it, else Disengage.
    //   H3_TRAP   1v1 vs a caster / healer: Freezing Arrow on it whenever it stands still, has none of our damage over
    //             time (Viper Sting is the sting: hunter.r1 bit 1) and is not in reach of a kill; Viper Sting goes into
    //             the trap (no damage, the drain runs on). Base: 0 Freezing Arrows and 0 Scatter Shots per Disc duel.
    enum : uint32 { H3_RANGE = 1, H3_FEIGN = 2, H3_PS = 4, H3_MANA = 8, H3_SCREAM = 16, H3_TRAP = 32 };
    inline bool HunterR3(Ctx& c, uint32 bit)
    {
        return c.bot->getClass() == CLASS_HUNTER && (uint32(Pm(c, PRM_HUNTER_R3)) & bit) != 0;
    }

    // H3_RANGE: reach of e's harmful spells - 30 yd for the specs without a range talent (Discipline / Holy priest, Holy
    // paladin, Restoration druid / shaman), 36 yd for the others (Shadow Reach, Arctic Reach, Grim Reach, ...)
    float HunterEnemyReach(Player* e)
    {
        uint8 const tab = AiFactory::GetPlayerSpecTab(e);
        switch (e->getClass())
        {
            case CLASS_PRIEST: return tab == 2 ? 36.0f : 30.0f;
            case CLASS_PALADIN: return tab == 0 ? 30.0f : 36.0f;
            case CLASS_DRUID:
            case CLASS_SHAMAN: return tab == 2 ? 30.0f : 36.0f;
            default: return 36.0f;
        }
    }

    // our own shot range (Auto Shot 35 yd + Hawk Eye)
    float HunterShotRange(Ctx& c)
    {
        SpellInfo const* si = sSpellMgr->GetSpellInfo(H_AUTO);
        return si ? si->GetMaxRange(false, c.bot) : 35.0f;
    }

    // Interrupt reflex shared by every role: any enemy healer cast, or a CC / long cast by anyone, in reach of one of
    // the kit's interrupts. Returns true when one went out.
    bool InterruptReflex(Ctx& c, Kit const& k, char const* what)
    {
        if (!k.interrupt[0])
            return false;
        for (Player* e : c.enemies)
        {
            Spell* sp = e->GetCurrentSpell(CURRENT_GENERIC_SPELL);
            if (!sp)
                sp = e->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
            if (!sp)
                continue;
            SpellInfo const* esi = sp->GetSpellInfo();
            bool channel = esi->IsChanneled();
            if (!channel && (sp->GetCastTime() < 1000 || sp->GetCastTimeRemaining() < 250))
                continue;
            // the healer: any real cast; others: CC or long casts
            if (!IsHealerP(e) && !BtPvp::IsCcSpell(esi) && sp->GetCastTime() < 1800 && !channel)
                continue;
            // hunter.r1 HR_SILENCE: the lone healer is in reach of a kill - the shot waits for its heal
            if (IsHealerP(e) && c.enemies.size() == 1 && Hp(e) < 60.0f && Hp(c.bot) > 35.0f && !esi->IsPositive() &&
                !BtPvp::IsCcSpell(esi) && sSpellMgr->GetFirstSpellInChain(esi->Id) != 8129 && HunterR1(c, HR_SILENCE))
                continue;
            for (uint32 id : k.interrupt)
                if (id && Cast(c, e, id, what, true))
                    return true;
        }
        return false;
    }

    // hunter.fable_variant, round 2 bits (MM only; bits 1-8 are in SpecHunterMM.h). 0 = the rules before. Found in the
    // lost duels vs Arms / Ret / Feral (E:\WoW\build\fable_mm_round2.md):
    //   HF_NOWASTE no Wing Clip / Concussive Shot / Frost Trap into Hand of Freedom, Bladestorm or another snare
    //              immunity (2.4-3.1 such casts per duel), Disengage from such a melee anyway; Hunter's Mark and a
    //              Tranquilizing Shot on a melee's enrage only when no damage shot is ready; Master's Call for a root, or
    //              for a snare only while the melee is free and Disengage is down (it was spent on the first Hamstring).
    //   HF_RAPID   Rapid Fire (it only speeds up Auto Shot / Steady Shot) only standing with room: no free melee within
    //              30 yd (a slowed one at 12+, a rooted one at 8+), and never while its aura is still up (Readiness).
    //   HF_STAND   kite cycle with hysteresis: run from a slowed melee until the gap is 18 yd (11 from a rooted one),
    //              then stand and shoot (Auto Shot, Steady Shot) until it is back at 10; before, the hunter hovered at
    //              8-14 yd, stopping for a tick at a time. During Deterrence it runs on to 28 yd instead of standing.
    //   HF_BUBBLE  a melee in Divine Shield / Hand of Protection next to us: Disengage / Deterrence / run, not stand.
    //   HF_TRAP    Scatter Shot -> Freezing Arrow on the lone melee on us (never used before), then out to max range
    //              first, bandage second (CcWindow).
    //   HF_STEALTH the enemy opened from stealth: Flare, then Frost Trap at our feet.
    //   HF_DETER   Deterrence into Bladestorm, and into Berserk / Recklessness / Avenging Wrath below 70% health.
    // night round 2026-11-18 (E:/WoW/build/fable_ranged_rogue.md):
    //   HF_STUCK   disarmed (Dismantle) with a melee on us: Disengage and Master's Call at once - Wing Clip is impossible,
    //              and both waited for "the melee is slowed" / "Disengage is down" (10 s at 0 yd, 100% -> 45%).
    //   HF_STEALTH2 a duel opponent that starts in stealth (never seen, so no ghost): Flare and Frost Trap at our feet.
    enum : uint32 { HF_NOWASTE = 16, HF_RAPID = 32, HF_STAND = 64, HF_BUBBLE = 128, HF_TRAP = 256, HF_STEALTH = 512,
                    HF_DETER = 1024, HF_STUCK = 2048, HF_STEALTH2 = 4096, HF_MELEE = 8192 };
    inline bool HunterV2(Ctx& c, uint32 bit)
    {
        return c.bot->getClass() == CLASS_HUNTER && (c.s->tab == 1 || HunterR1(c, HR_ALLSPEC)) &&
               (uint32(Pm(c, PRM_HUNTER_FABLE_VARIANT)) & bit) != 0;
    }

    // a snare cannot land on u now
    bool SnareImmune(Unit* u)
    {
        if (u->HasAura(A_HOF) || u->HasAura(A_BLADESTORM) || u->HasAura(A_DIVINE_SHIELD))
            return true;
        for (AuraEffect const* eff : u->GetAuraEffectsByType(SPELL_AURA_MECHANIC_IMMUNITY))
            if (eff->GetMiscValue() == MECHANIC_SNARE)
                return true;
        return false;
    }

    // our own damage over time on u (it would break a Scatter Shot / Freezing Trap at once)
    bool OwnDotOn(Ctx& c, Unit* u)
    {
        for (AuraType at : {SPELL_AURA_PERIODIC_DAMAGE, SPELL_AURA_PERIODIC_LEECH})
            for (AuraEffect const* eff : u->GetAuraEffectsByType(at))
                if (CcOurs(c, eff->GetCasterGUID()))
                    return true;
        return false;
    }

    // HF_RAPID: Rapid Fire pays only for shots fired standing
    bool HunterRapidOk(Ctx& c)
    {
        Player* bot = c.bot;
        if (bot->HasAura(Rank(c, H_RAPID)) || MovingNow(bot))
            return false;
        Player* m = MeleeOn(c, bot, 30.0f);
        if (!m)
            return true;
        float d = Dist(bot, m);
        return (Rooted(m) && d >= 8.0f) || (Slowed(m) && d >= 12.0f);
    }

    // room for a cast-time shot: no melee within 15 yd; HF_STAND: or that melee is rooted / slowed far enough away
    bool HunterCastRoom(Ctx& c)
    {
        Player* m = MeleeOn(c, c.bot, 15.0f);
        if (!m)
            return true;
        if (!HunterV2(c, HF_STAND))
            return false;
        float d = Dist(c.bot, m);
        return (Rooted(m) && d >= 7.0f) || (Slowed(m) && d >= 12.0f);
    }

    void RangedTick(Ctx& c, RangedSpec const& sp)
    {
        Kit const& k = *sp.kit;
        Player* bot = c.bot;
        BotState& s = *c.s;
        // our CC on the target: hit through it when it is low / about to end (warlocks time their own hits)
        CcHitThrough ccHit(c, bot->getClass() == CLASS_WARLOCK ? 0 : int32(Pm(c, PRM_CC_CAST_LEAD_MS)));
        Player* tgt = DamageTarget(c);
        Player* onMe = MeleeOn(c, bot, 8.0f);
        // a free melee running at us is handled like one on us (slow at range, keep kiting) until it is slowed
        if (!onMe)
            if (Player* ch = MeleeOn(c, bot, 13.0f))
                if (ch->GetVictim() == bot && !Slowed(ch))
                    onMe = ch;
        Player* onHealer = c.healer && c.healer != bot ? MeleeOn(c, c.healer, 6.0f) : nullptr;
        // Our team just put the shot target into a breakable CC: stop shooting it (cast and auto attack).
        if (Spell* cs = bot->GetCurrentSpell(CURRENT_GENERIC_SPELL))
            if (Unit* st = cs->m_targets.GetUnitTarget())
                if (st != bot && InBreakableCc(st) && !(sp.KeepCcCast && sp.KeepCcCast(c, st)))
                {
                    bot->InterruptSpell(CURRENT_GENERIC_SPELL);
                    Act(c, "cancel shot (target in our cc)");
                }
        if (Spell* ar = bot->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL))
            if (Unit* st = ar->m_targets.GetUnitTarget())
                if (InBreakableCc(st))
                    bot->InterruptSpell(CURRENT_AUTOREPEAT_SPELL);
        bool casting = Casting(bot);

        // off-GCD reflexes first ------------------------------------------------------------
        if (InterruptReflex(c, k, "silencing shot on cast"))
            return;
        if (sp.Reflex && sp.Reflex(c, tgt, onMe, ManaPct(bot)))
            return;

        // Guide (MM duel notes): pre-immunity when a gap-closer is coming (warrior 8-25 yd with Intercept ready, DK
        // within 30 yd with Death Grip ready) - before it lands, not after.
        if (k.immune && !bot->HasAura(Rank(c, k.immune)) && Hp(bot) < 80.0f && Ready(c, Rank(c, k.immune)))
            for (Player* e : c.enemies)
            {
                if (Controlled(e) || (e->GetVictim() != bot && e->GetTarget() != bot->GetGUID()))
                    continue;
                float de = Dist(e, bot);
                for (GapCloserInfo const& g : ENEMY_GAPCLOSERS)
                {
                    if (e->getClass() != g.cls || de < g.minR || de > g.maxR || !e->HasSpell(g.spell) ||
                        e->GetSpellCooldownDelay(g.spell) != 0)
                        continue;
                    if (Cast(c, bot, k.immune, g.cls == CLASS_WARRIOR ? "pre-deterrence (intercept)" : "pre-deterrence (death grip)"))
                    {
                        s.kiteUntil = c.now + 5000;
                        return;
                    }
                }
            }
        // Cooldown reset only when the immunity, the escape and the short CC are all on cooldown
        // (hunter.r1 HR_READY: not into a Deterrence that still runs, not above 70% health)
        if (k.reset && onMe && OnCd(bot, Rank(c, k.immune)) && OnCd(bot, Rank(c, k.escape)) && OnCd(bot, Rank(c, k.ccShort)) &&
            !(HunterR1(c, HR_READY) && (bot->HasAura(Rank(c, k.immune)) || Hp(bot) > 70.0f)) &&
            Cast(c, bot, k.reset, "readiness (spacing tools down)", true))
            return;

        // Defensive --------------------------------------------------------------------------
        bool immuneUp = k.immune && bot->HasAura(Rank(c, k.immune));
        if (onMe && Hp(bot) < 35.0f && !immuneUp)
        {
            SetState(c, St::Defensive);
            if (k.immune && Cast(c, bot, k.immune, "deterrence"))
                return;
        }

        // Peel for our healer ------------------------------------------------------------------
        if (onHealer && !PhysImmune(onHealer))
        {
            SetState(c, St::Peel);
            // freedom on a rooted / snared healer
            if (k.freedomAlly && Slowed(c.healer) && Cast(c, c.healer, k.freedomAlly, "master's call on healer"))
                return;
            if (k.ccLongGround && Hp(c.healer) < 55.0f && Hp(onHealer) > 25.0f && BtPvp::DrAllows(onHealer, Rank(c, k.ccLongGround)) &&
                !FearImmune(onHealer) && CastAt(c, onHealer, k.ccLongGround, "freezing arrow peel"))
                return;
            if (k.ccShort && Hp(c.healer) < 70.0f && Dist(bot, onHealer) <= 15.0f && BtPvp::DrAllows(onHealer, Rank(c, k.ccShort)) &&
                Cast(c, onHealer, k.ccShort, "scatter shot peel"))
                return;
            if (k.slowRanged && !Slowed(onHealer) && !onHealer->HasAura(A_HOF) &&
                !(bot->getClass() == CLASS_WARLOCK && (uint32(Pm(c, PRM_WARLOCK_R2)) & 8u) && onHealer->HasAura(A_BLADESTORM)) &&
                Cast(c, onHealer, k.slowRanged, "concussive shot peel"))
                return;
        }
        if (!casting && TeamTick(c, k))
            return;
        // core.anti_restealth (AntiRestealth.h): keep a DoT on a rogue that runs or is feared
        if (!casting && AntiRestealth(c))
            return;

        // Enemy melee on me ------------------------------------------------------------------------
        if (onMe && !PhysImmune(onMe))
        {
            float d = Dist(bot, onMe);
            bool slowed = Slowed(onMe);
            int nMelee = 0;
            bool dkOnMe = false;
            for (Player* e : c.enemies)
                if (IsMeleeP(e) && !Controlled(e) && Dist(e, bot) <= 8.0f)
                {
                    ++nMelee;
                    if (e->getClass() == CLASS_DEATH_KNIGHT)
                        dkOnMe = true;
                }
            // Two melee or a DK on us: immunity early, then kite to the healer / a pillar.
            if ((nMelee >= 2 || dkOnMe) && Hp(bot) < 70.0f && !immuneUp && k.immune &&
                Cast(c, bot, k.immune, "deterrence (2 melee / dk)"))
            {
                s.kiteUntil = c.now + 5000;
                return;
            }
            // HF_DETER: Deterrence into the melee's burst, not at 35% after it
            if (!immuneUp && k.immune && d <= 8.0f && HunterV2(c, HF_DETER) &&
                (onMe->HasAura(A_BLADESTORM) ||
                 (Hp(bot) < 70.0f && (onMe->HasAura(50334) || onMe->HasAura(1719) || onMe->HasAura(31884)))) &&
                Cast(c, bot, k.immune, "deterrence (melee burst)"))
            {
                s.kiteUntil = c.now + 5000;
                return;
            }
            // HF_NOWASTE: no snare into Hand of Freedom / Bladestorm
            bool const noSnare = HunterV2(c, HF_NOWASTE) && SnareImmune(onMe);
            // HF_STUCK: disarmed - no Wing Clip, no shot
            bool const stuck = HunterV2(c, HF_STUCK) && bot->HasAuraType(SPELL_AURA_MOD_DISARM);
            if (!immuneUp)
            {
                // contact only to land the melee snare, then escape and kite
                // hunter.r1 HR_WCLIP: our Wing Clip is on it already (Dash / Sprint: still above the "slowed" speed)
                bool clipOn = false;
                if (k.slowMelee && HunterR1(c, HR_WCLIP))
                    if (Aura* wc = onMe->GetAura(Rank(c, k.slowMelee), bot->GetGUID()))
                        clipOn = wc->GetDuration() > 2000;
                if (k.slowMelee && d <= 5.0f && !slowed && !noSnare && !clipOn && Cast(c, onMe, k.slowMelee, "wing clip"))
                    return;
                // (warlock.fable_variant WAF_STAND, Affliction: no kite, the curse is Curse of Agony - no Curse of Exhaustion here)
                bool const affStand = bot->getClass() == CLASS_WARLOCK && s.tab == 0 &&
                                      ((uint32(Pm(c, PRM_WARLOCK_FABLE_VARIANT)) & 1u) != 0 ||
                                       ((uint32(Pm(c, PRM_WARLOCK_FABLE_VARIANT)) & 1024u) != 0 &&
                                        (onMe->getClass() == CLASS_ROGUE || onMe->getClass() == CLASS_DEATH_KNIGHT)) ||
                                       ((uint32(Pm(c, PRM_WARLOCK_FABLE_VARIANT)) & 512u) != 0 &&
                                        (onMe->getClass() == CLASS_ROGUE || onMe->getClass() == CLASS_DRUID)));
                // (warlock.r2 bit 8: a team fight with our healer alive - no Curse of Exhaustion, the curse is Curse of Agony)
                bool const lockNoExh = bot->getClass() == CLASS_WARLOCK && (uint32(Pm(c, PRM_WARLOCK_R2)) & 8u) != 0 && !bot->duel &&
                                       c.enemies.size() >= 2 && c.healer && c.healer != bot;
                if (k.slowRanged && !slowed && !noSnare && !affStand && !lockNoExh && d > 5.5f && Cast(c, onMe, k.slowRanged, "concussive shot self-peel"))
                    return;
                if (k.slowAoe && d <= 5.0f && !noSnare && Cast(c, bot, k.slowAoe, "frost trap"))
                    return;
                // two melee: take the second one out (short CC, then the long ground CC) and kite the first
                if (nMelee >= 2)
                    for (Player* e : c.enemies)
                    {
                        if (e == onMe || !IsMeleeP(e) || Controlled(e) || Dist(e, bot) > 15.0f || e == tgt)
                            continue;
                        if (k.ccShort && BtPvp::DrAllows(e, Rank(c, k.ccShort)) && Cast(c, e, k.ccShort, "scatter second melee"))
                            return;
                        if (k.ccLongGround && !FearImmune(e) && CastAt(c, e, k.ccLongGround, "freezing arrow second melee"))
                            return;
                    }
                float leapFacing = 0.0f;
                // (HR_WCLIP: our Wing Clip on a sprinting melee is all the slow there is - Disengage does not wait for more)
                if (k.escape && d <= 6.0f && (slowed || nMelee >= 2 || noSnare || stuck || clipOn) && !Rooted(bot) && Ready(c, Rank(c, k.escape)) &&
                    LeapFacing(c, onMe, leapFacing))
                {
                    if (MovingNow(bot))
                        StopMove(c);
                    // turned for the duel area (LeapFacing), not always straight at the melee
                    bot->SetOrientation(leapFacing);
                    bot->SetFacingTo(leapFacing);
                    if (Cast(c, bot, k.escape, "disengage"))
                    {
                        s.kiteUntil = c.now + 2500;
                        return;
                    }
                }
                // snared / chained ourselves: freedom
                // (HF_NOWASTE: kept for a root, or a snare while the melee is free and the escape is down)
                if (k.freedomSelf && Slowed(bot) && d <= (stuck ? 12.0f : 6.0f) &&
                    (!HunterV2(c, HF_NOWASTE) || Rooted(bot) || stuck || (!slowed && OnCd(bot, Rank(c, k.escape)))) &&
                    Cast(c, bot, k.freedomSelf, "master's call self"))
                    return;
            }
            // Core model (owner): always mobile. Kite and shoot on the move; melee contact is a tool (melee snare
            // above), a state only while we are rooted and cannot move.
            if (Rooted(bot) && !immuneUp)
                SetState(c, St::MeleeContact);
            else
                SetState(c, St::Kite);
        }
        else if (!onHealer)
            SetState(c, tgt ? St::Ranged : St::Approach);

        // upkeep (aspects / mana) ------------------------------------------------------------------
        float mana = ManaPct(bot);
        if (sp.Maintain && sp.Maintain(c, tgt, onMe, mana))
            return;

        // Movement and attack mode by state -----------------------------------------------------------
        // Kite / MeleeContact need the melee; a state kept from an earlier tick (peel / immune branches) without it
        // falls back to ranged (v68 crash: onMe null in Kite).
        // HF_STAND: the kite goes on beyond the 8 yd of "on me" - from a slowed melee until the gap is open, and for the
        // whole Deterrence
        bool const v2stand = HunterV2(c, HF_STAND);
        if (v2stand && !onMe && !onHealer && !Rooted(bot))
        {
            bool const det = k.immune && bot->HasAura(Rank(c, k.immune));
            if (s.kiteRun || det)
                if (Player* ch = MeleeOn(c, bot, det ? 28.0f : 19.0f))
                    if (!PhysImmune(ch) && (det || Slowed(ch)))
                    {
                        onMe = ch;
                        SetState(c, St::Kite);
                    }
        }
        if (!onMe)
            s.kiteRun = false;
        if (!onMe && (s.st == St::Kite || s.st == St::MeleeContact))
            SetState(c, tgt ? St::Ranged : St::Approach);
        switch (s.st)
        {
            case St::MeleeContact:
            {
                // rooted: we cannot move - melee + melee strike in reach, otherwise shoot (gap tools above)
                if (Dist(bot, onMe) > 5.0f)
                {
                    tgt = tgt ? tgt : (InBreakableCc(onMe) ? nullptr : onMe);
                    break;
                }
                MeleeOnTarget(c, onMe);
                PetAttack(c, onMe);
                if (k.meleeStrike && Cast(c, onMe, k.meleeStrike, "raptor strike (rooted)"))
                    return;
                return;
            }
            case St::Kite:
            {
                float d = Dist(bot, onMe);
                bool meleeFree = !Slowed(onMe) && !Controlled(onMe);
                bool run = d < 10.0f || c.now < s.kiteUntil || (meleeFree && d < 14.0f);
                if (v2stand)
                {
                    // run phase until the gap is open, then stand and shoot until the melee is back at 10 yd
                    if (run)
                        s.kiteRun = true;
                    else if (meleeFree || d >= (Rooted(onMe) ? 11.0f : 18.0f))
                        s.kiteRun = false;
                    run = run || s.kiteRun || (immuneUp && d < 28.0f);
                }
                // hunter.r1 HR_DETFACE: Deterrence works from the front only. A melee next to us that is at least as fast
                // as we are hits our back all the way - stand and face it for these 5 s (no attack possible anyway).
                if (immuneUp && HunterR1(c, HR_DETFACE) && d <= 7.0f && !Rooted(onMe) && !Controlled(onMe) &&
                    bot->GetSpeedRate(MOVE_RUN) <= onMe->GetSpeedRate(MOVE_RUN) + 0.02f)
                {
                    if (MovingNow(bot))
                        StopMove(c);
                    if (bot->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL))
                        bot->InterruptSpell(CURRENT_AUTOREPEAT_SPELL);
                    if (!bot->HasInArc(float(M_PI) * 0.5f, onMe))
                    {
                        Face(bot, onMe);
                        Act(c, "face the melee (deterrence)");
                    }
                    return;
                }
                // HF_MELEE: the melee is in reach and at least as fast as we are (we are snared, it is not): the run gains
                // nothing and shows it our back (no dodge / parry, no shot: 57 kite moves and ~3 damage shots per rogue duel).
                // Fight it face to face (auto attack, Raptor Strike) until a tool is back - the peel block above runs first
                // every tick (Wing Clip, Scatter, Disengage, Master's Call).
                if (run && HunterV2(c, HF_MELEE) && d <= 5.5f && !Rooted(onMe) && !Controlled(onMe) && !immuneUp && !PhysImmune(onMe) &&
                    bot->GetSpeedRate(MOVE_RUN) <= onMe->GetSpeedRate(MOVE_RUN) + 0.02f)
                {
                    if (MovingNow(bot) && s.moving)
                        StopMove(c);
                    MeleeOnTarget(c, onMe);
                    PetAttack(c, onMe);
                    if (!casting && k.meleeStrike)
                        Cast(c, onMe, k.meleeStrike, "raptor strike (cannot outrun)");
                    return;
                }
                if (run)
                {
                    float x, y, z;
                    Unit* shotT = tgt ? tgt : (InBreakableCc(onMe) ? nullptr : onMe);
                    if (shotT)
                        PetAttack(c, shotT);
                    // (the attack mode is armed at the next stop: arming needs facing, which would turn us backwards
                    // on the run. An armed Auto Shot / attack victim keeps the bot turned to the target on a running
                    // spline = backpedal, so both are dropped for the run.)
                    if (bot->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL))
                        bot->InterruptSpell(CURRENT_AUTOREPEAT_SPELL);
                    if (bot->GetVictim())
                        bot->AttackStop();
                    // shoot on the move: one instant per GCD
                    if (!casting && shotT && !immuneUp && sp.Rotation && sp.Rotation(c, shotT, mana, true))
                        return;
                    if (AwayPoint(c, onMe, 8.0f, c.healer && c.healer != bot ? c.healer : nullptr, x, y, z))
                    {
                        MoveTo(c, x, y, z, "kite");
                        return;
                    }
                    // cornered: fight where we stand
                    MeleeOnTarget(c, onMe);
                    if (k.meleeStrike)
                        Cast(c, onMe, k.meleeStrike, "raptor strike (cornered)");
                    return;
                }
                // far enough: stop, shoot (stop-and-go)
                if (MovingNow(bot))
                    StopMove(c);
                tgt = tgt ? tgt : (InBreakableCc(onMe) ? nullptr : onMe);
                break;
            }
            default:
                break;
        }

        if (!tgt)
        {
            // HF_STEALTH2: the duel opponent is in stealth and we never saw it (no ghost) - it comes for its opener
            bool freshGhost = false;  // (the coach remembers positions from the duel before: only a fresh one counts)
            for (Ctx::Ghost const& g : c.hidden)
                if (g.age <= 12000 && g.p->IsAlive() && g.p->HasStealthAura())
                    freshGhost = true;
            if (c.enemies.empty() && !freshGhost && !casting && HunterV2(c, HF_STEALTH2) && bot->duel && bot->duel->Opponent &&
                bot->duel->Opponent->IsAlive() && bot->duel->Opponent->HasStealthAura())
            {
                uint32 const flare = Rank(c, 1543);
                if (flare && Ready(c, flare) &&
                    bot->CastSpell(bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), flare, false) == SPELL_CAST_OK)
                {
                    Act(c, "flare (stealth opener, unseen)");
                    return;
                }
                if (k.slowAoe && Cast(c, bot, k.slowAoe, "frost trap (stealth opener, unseen)"))
                    return;
            }
            // HF_STEALTH: the enemy went into stealth for its opener - Flare, then Frost Trap at our feet
            if (c.enemies.empty() && !casting && HunterV2(c, HF_STEALTH))
                for (Ctx::Ghost const& g : c.hidden)
                {
                    if (!g.p->IsAlive() || g.age > 12000 || !g.p->HasStealthAura())
                        continue;
                    uint32 const flare = Rank(c, 1543);
                    if (flare && Ready(c, flare) &&
                        bot->CastSpell(bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), flare, false) == SPELL_CAST_OK)
                    {
                        Act(c, "flare (stealth opener)");
                        return;
                    }
                    if (k.slowAoe && Cast(c, bot, k.slowAoe, "frost trap (stealth opener)"))
                        return;
                    break;
                }
            // HF_BUBBLE: a melee in Divine Shield / Hand of Protection near us - get away from it instead of standing
            // (mage.fable_variant MF_IMMUNE: the same for a mage - it stood 9 s at 0.5 yd from a bubbled Ret, 90% -> 55%)
            if (HunterV2(c, HF_BUBBLE) || (bot->getClass() == CLASS_MAGE && (uint32(Pm(c, PRM_MAGE_FABLE_VARIANT)) & 4u) != 0))
                for (Player* e : c.enemies)
                {
                    float const de = Dist(bot, e);
                    if (!IsMeleeP(e) || !PhysImmune(e) || Controlled(e) || de > 24.0f)
                        continue;
                    if (sp.ArmAttack)
                        sp.ArmAttack(c, nullptr);
                    PetAttack(c, nullptr);
                    float lf = 0.0f, x, y, z;
                    if (k.escape && de <= 7.0f && !Rooted(bot) && !casting && Ready(c, Rank(c, k.escape)) && LeapFacing(c, e, lf))
                    {
                        if (MovingNow(bot))
                            StopMove(c);
                        bot->SetOrientation(lf);
                        bot->SetFacingTo(lf);
                        if (Cast(c, bot, k.escape, "disengage (enemy immune)"))
                            return;
                    }
                    if (k.immune && de <= 8.0f && Hp(bot) < 60.0f && !bot->HasAura(Rank(c, k.immune)) &&
                        Cast(c, bot, k.immune, "deterrence (enemy immune)"))
                        return;
                    if (k.freedomSelf && Slowed(bot) && de <= 10.0f && Cast(c, bot, k.freedomSelf, "master's call (enemy immune)"))
                        return;
                    if (AwayPoint(c, e, 8.0f, nullptr, x, y, z))
                    {
                        MoveTo(c, x, y, z, "kite (enemy immune)");
                        return;
                    }
                }
            // HF_TRAP: our Scatter Shot / Freezing Trap on a melee - out to max range first
            if (HunterV2(c, HF_TRAP) && !casting && !Rooted(bot))
            {
                CcWin w;
                float x, y, z;
                if (OurCcWindow(c, w) && IsMeleeP(w.t) && w.endMs > 1200 && Dist(bot, w.t) < 26.0f &&
                    AwayPoint(c, w.t, 9.0f, nullptr, x, y, z))
                {
                    PetAttack(c, nullptr);
                    MoveTo(c, x, y, z, "cc window: to max range");
                    return;
                }
            }
            // hunter.r3 H3_RANGE: our trap on a caster that reaches 30 yd - the free moment to step out of its reach
            if (HunterR3(c, H3_RANGE) && c.enemies.size() == 1 && !casting && !Rooted(bot))
            {
                CcWin w;
                float x, y, z;
                if (OurCcWindow(c, w) && !IsMeleeP(w.t) && w.endMs > 1200 && HunterShotRange(c) - HunterEnemyReach(w.t) >= 8.0f &&
                    Dist(bot, w.t) < HunterShotRange(c) - 4.0f && AwayPoint(c, w.t, 8.0f, nullptr, x, y, z))
                {
                    PetAttack(c, nullptr);
                    MoveTo(c, x, y, z, "cc window: out of its reach");
                    return;
                }
            }
            // our own CC on the enemy: bandage / heal / rebuff / distance instead of standing (CcWindow.h)
            if (CcWindowTick(c, false))
            {
                PetAttack(c, nullptr);
                return;
            }
            // only an immune enemy left (Divine Shield / Ice Block): stay armed on it so the first shot goes out
            // the moment it drops (our priest Mass Dispels it); no pet, no damage spells
            Player* imm = nullptr;
            for (Player* e : c.enemies)
                if (DamageImmune(e) && !InBreakableCc(e))
                    imm = e;
            if (sp.ArmAttack)
                sp.ArmAttack(c, imm);
            PetAttack(c, nullptr);
            if (imm && Dist(bot, imm) <= 33.0f && Los(bot, imm))
            {
                if (MovingNow(bot) && c.s->moving)
                    StopMove(c);
                return;
            }
            // approach the enemy team / stay with the healer
            Player* any = nullptr;
            for (Player* e : c.enemies)
                if (!any || Dist(bot, e) < Dist(bot, any))
                    any = e;
            if (any && (Dist(bot, any) > 30.0f || !Los(bot, any)) && !InBreakableCc(any))
                MoveTo(c, any->GetPositionX(), any->GetPositionY(), any->GetPositionZ(), "approach");
            else if (MovingNow(bot) && c.s->moving)
                StopMove(c);
            return;
        }

        PetAttack(c, tgt);

        // hunter.r3 H3_RANGE: a lone caster that reaches 30 yd - fight it from beyond that
        float farR = 33.0f;
        s.shotFar = 0.0f;
        if (HunterR3(c, H3_RANGE) && c.enemies.size() == 1 && !onMe && !IsMeleeP(tgt) && s.st != St::Kite && s.st != St::MeleeContact)
        {
            float const myR = HunterShotRange(c);
            float const reach = HunterEnemyReach(tgt);
            if (myR - reach >= 8.0f)
            {
                farR = myR - 2.5f;
                s.shotFar = myR - 1.5f;
                float const d0 = Dist(bot, tgt);
                // (r3a cells: a priest that follows keeps us inside its reach for good - 106 "outrange" moves and 0.8
                // Auto Shots per duel, 13k damage instead of 38k. So one try of 3 s; when the target is still in reach
                // after it, it is chasing: stand and fight, next try 12 s later.)
                if (d0 < reach + 1.5f)
                {
                    if (!s.rangeRun && c.now - s.rangeRunEndMs > 12000)
                    {
                        s.rangeRun = true;
                        s.rangeRunStartMs = c.now;
                    }
                }
                else if (d0 >= std::min(reach + 5.0f, farR - 1.0f))
                    s.rangeRun = false;
                if (s.rangeRun && c.now - s.rangeRunStartMs > 3000)
                {
                    s.rangeRun = false;
                    s.rangeRunEndMs = c.now;
                }
                if (s.rangeRun && !Rooted(bot))
                {
                    // (as in the kite: an armed Auto Shot keeps us turned to the target on the run)
                    if (bot->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL))
                        bot->InterruptSpell(CURRENT_AUTOREPEAT_SPELL);
                    if (bot->GetVictim())
                        bot->AttackStop();
                    if (!casting && !InBreakableCc(tgt))
                    {
                        if (k.slowRanged && !Slowed(tgt) && !SnareImmune(tgt) && Cast(c, tgt, k.slowRanged, "concussive shot (outrange)"))
                            return;
                        if (sp.Rotation && sp.Rotation(c, tgt, mana, true))
                            return;
                    }
                    float x, y, z;
                    if (AwayPoint(c, tgt, 8.0f, nullptr, x, y, z))
                    {
                        MoveTo(c, x, y, z, "outrange");
                        return;
                    }
                }
            }
            else
                s.rangeRun = false;
        }
        else
            s.rangeRun = false;

        // Ranged positioning: in range + LOS of the target, healer in LOS / range.
        float dt = Dist(bot, tgt);
        bool losT = Los(bot, tgt);
        if (s.st != St::Kite && (dt > farR || !losT))
        {
            MoveTo(c, tgt->GetPositionX(), tgt->GetPositionY(), tgt->GetPositionZ(), "to range/los");
            return;
        }
        // mage.fable_variant MF_WINDOW (16): a stunned target next to us (Deep Freeze) is a cast window, not a dead zone -
        // a mage has none. Snared by Crippling Poison the step-out took 4 of the 5 stun seconds (one Ice Lance came of it).
        bool const mageStunWin = bot->getClass() == CLASS_MAGE && (uint32(Pm(c, PRM_MAGE_FABLE_VARIANT)) & 16u) != 0 &&
                                 tgt->getClass() != CLASS_DRUID && tgt->HasAuraType(SPELL_AURA_MOD_STUN) && HardCcLeft(tgt) > 1500;
        // shaman.no_deadzone: a shaman has no minimum range. Elemental vs Holy paladin stepped "out of dead zone" for the
        // whole duel (16 of 16 lost, 290 s average, 465 step samples and 0.9 Flame Shocks per duel: FABLE_SHAMAN_R1.md)
        bool const shamNoDz = bot->getClass() == CLASS_SHAMAN && Pm(c, PRM_SHAMAN_NO_DEADZONE) > 0.5f;
        if (dt < 6.0f && !onMe && s.st != St::MeleeContact && !mageStunWin && !shamNoDz)
        {
            // target is a non-melee too close for the ranged attack: step out
            float x, y, z;
            if (AwayPoint(c, tgt, 6.0f, nullptr, x, y, z))
            {
                MoveTo(c, x, y, z, "out of dead zone");
                return;
            }
        }
        if (c.healer && c.healer != bot && (Dist(bot, c.healer) > 35.0f || !Los(bot, c.healer)) && !onMe)
        {
            MoveTo(c, c.healer->GetPositionX(), c.healer->GetPositionY(), c.healer->GetPositionZ(), "to healer los");
            return;
        }
        else if (MovingNow(bot) && s.st != St::Kite)  // a kite spline left running would carry us backwards while we face the target
            StopMove(c);

        if (sp.ArmAttack)
            sp.ArmAttack(c, tgt);
        if (casting)
            return;

        // Offensive rotation (GCD) ------------------------------------------------------------------
        bool pressured = onMe != nullptr;
        // guide: burst early (it makes a warrior burn Shield Block / Wall), whenever we have space
        if (!pressured && !Rooted(bot) && (!HunterV2(c, HF_RAPID) || HunterRapidOk(c)))
            for (uint32 b : k.burst)
                if (b && !(HunterR3(c, H3_PS) && tgt->HasAura(P_PAINSUP)) && Cast(c, bot, b, "rapid fire"))
                    return;
        if (sp.Rotation && sp.Rotation(c, tgt, mana, false))
            return;
        // cast-time filler only when nothing can reach / interrupt us
        if (sp.Filler && !pressured && !MeleeOn(c, bot, 15.0f) && !InterruptThreat(c, 1600) && !MovingNow(bot) &&
            sp.Filler(c, tgt))
            return;
    }
}  // namespace BrainImpl
