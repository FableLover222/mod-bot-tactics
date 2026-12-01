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

    // SHAMAN_DPS_R1 (ele.r1 / enh.r1 bit SDR_KICKSAVE): Wind Shear (6 s cooldown, 2 s school lock - Spell.dbc 57994) is
    // kept for heals, CC and casts that lock the healer's heals. A Disc / Holy priest's Mind Blast is not kicked: a
    // 2 s lock of its damage school costs the healer nothing, and the next Penance / Flash Heal then meets a Wind Shear on
    // cooldown
    // (bench4 live55 baseline: 4.75 Wind Shears per match on a healer's damage casts, 1.5 on heals).
    enum : uint32 { SDR_KICKSAVE = 1 };
    // ele.r1 bits (SpecShamanEle.h)
    enum : uint32 { ER1_EM = 2, ER1_TSPEEL = 4, ER1_NOHEALFS = 8, ER1_GROUNDDK = 32 };
    inline uint32 ShamDpsR1(Ctx& c)
    {
        if (c.bot->getClass() != CLASS_SHAMAN)
            return 0;
        if (c.s->tab == 0)
            return uint32(Pm(c, PRM_ELE_R1));
        if (c.s->tab == 1)
            return uint32(Pm(c, PRM_ENH_R1));
        return 0;
    }
    inline bool ShamKickSave(Ctx& c, Player* e, SpellInfo const* esi)
    {
        if (!(ShamDpsR1(c) & SDR_KICKSAVE) || !IsHealerP(e) || esi->IsPositive() || BtPvp::IsCcSpell(esi))
            return false;
        // (sh2-sh4 bench: the Wind Shears on a Disc's casts were Mana Burn 232, Penance heal 108, Penance damage 58, Mind
        // Blast 53, Hymn of Hope 23, Smite / Holy Fire 15 each. The Mana Burns go at OUR healer (550 landed on our Disc in the
        // day's ~70 Elemental matches): the kick keeps her mana and stays - sh2 with the first version of this bit (no kick on any
        // damage cast) fell from 5-27 to 1-31. A cast of the healer's own heal school (Holy: Smite, Holy Fire, Penance
        // damage; Nature for a shaman / druid) locks her heals for 2 s and stays kicked. Saved: Mind Blast and the like.)
        if (sSpellMgr->GetFirstSpellInChain(esi->Id) == 8129)
            return false;
        uint32 healMask = 0;
        switch (e->getClass())
        {
            case CLASS_PRIEST: case CLASS_PALADIN: healMask = SPELL_SCHOOL_MASK_HOLY; break;
            case CLASS_SHAMAN: case CLASS_DRUID: healMask = SPELL_SCHOOL_MASK_NATURE; break;
            default: break;
        }
        return !(esi->GetSchoolMask() & healMask);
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
            if (ShamKickSave(c, e, esi))
                continue;
            // hunter.r1 HR_SILENCE: the lone healer is in reach of a kill - the shot waits for its heal
            if (IsHealerP(e) && c.enemies.size() == 1 && Hp(e) < 60.0f && Hp(c.bot) > 35.0f && !esi->IsPositive() &&
                !BtPvp::IsCcSpell(esi) && sSpellMgr->GetFirstSpellInChain(esi->Id) != 8129 && HunterR1(c, HR_SILENCE))
                continue;
            if (!MgKickGate(c, e, sp))  // mg.mode bit 4 (MindGames.h): early / late / save / skip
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

    // hunter.vs_melee (Params.h; all three hunter specs; 0 = the rules before). Arena replay
    // parena_20261124_211927_Red_2v2 (Assassination rogue + Disc vs MM hunter + Disc): the hunter spent most of the
    // match 0-4 yd from the rogue under Crippling Poison (30% run speed). Every tick with the rogue in reach went to
    // HF_MELEE "raptor strike (cannot outrun)" (59 samples) or a kite at 30% speed (50). The anti-melee tools sit
    // behind 1v1-only rules (HF_TRAP Scatter -> Freezing Arrow: c.enemies.size() == 1; HF_STEALTH Flare: no enemy
    // visible); Master's Call on ourselves waits for "the melee is free and Disengage is down" (HF_NOWASTE; the rogue
    // is clipped, so never); Disengage waits for a slowed melee and lands us 15 yd away still at 30%; Deterrence waits
    // for 35% health. 0 Scatter Shots, Freezing Arrows, Deterrences, Flares.
    //   HM_CHAIN    the melee on us gets our short hold (MM Scatter Shot - no minimum range -, BM Intimidation, SV
    //               Wyvern Sting) when the long CC can follow (or we are low and an escape can); then pet and shots
    //               off it, out of its reach (Disengage, Master's Call, walk), Freezing Arrow on it - or Freezing Trap
    //               at our feet when it stands on us (it walks through when the hold ends). No hold on a unit with
    //               our team's damage over time on it (it would break at once).
    //   HM_DETER    Deterrence into the burst: health fell 18% within 3 s with a melee within 6 yd (below 80%), or the
    //               moment a stun / loss of control on us ends with the melee on us (below 75%). During it: face the
    //               melee (as hunter.r1 bit 8; parry / deflect work from the front only).
    //   HM_FREE     snared / rooted with a melee within 8 yd: Master's Call on ourselves (removes Crippling Poison /
    //               Hamstring and keeps snares off for 4 s), then Wing Clip / Frost Trap in melee and Disengage away.
    //   HM_NORAPTOR HF_MELEE's stand-and-Raptor-Strike only as the last resort: Disengage, Master's Call and the short
    //               hold all on cooldown.
    //   HM_PET      the pet goes onto the melee on us (not onto the shot target), and its root / stun (Pin, Web, Venom
    //               Web Spray, Sonic Blast) and BM Intimidation peel it.
    //   HM_FLARE    arena: Flare while a never-seen enemy is in stealth (on the point between us and our healer), and
    //               on the spot where a stealthed enemy vanished within the last 3 s.
    enum : uint32 { HM_CHAIN = 1, HM_DETER = 2, HM_FREE = 4, HM_NORAPTOR = 8, HM_PET = 16, HM_FLARE = 32 };
    enum : uint32
    {
        HM_INTIM = 19577, HM_INTIM_STUN = 24394, HM_WYVERN = 19386, HM_FTRAP = 1499, HM_FLARE_ID = 1543
    };
    inline bool HunterVm(Ctx& c, uint32 bit)
    {
        return c.bot->getClass() == CLASS_HUNTER && (uint32(Pm(c, PRM_HUNTER_VS_MELEE)) & bit) != 0;
    }

    // damage over time from our team (us, our pet, a teammate) on u: a Scatter Shot / Wyvern Sting would break at once
    bool HmTeamDotOn(Ctx& c, Unit* u)
    {
        for (AuraType at : {SPELL_AURA_PERIODIC_DAMAGE, SPELL_AURA_PERIODIC_LEECH, SPELL_AURA_PERIODIC_DAMAGE_PERCENT})
            for (AuraEffect const* eff : u->GetAuraEffectsByType(at))
            {
                if (CcOurs(c, eff->GetCasterGUID()))
                    return true;
                for (Player* a : c.allies)
                    if (a->GetGUID() == eff->GetCasterGUID())
                        return true;
            }
        return false;
    }

    // our short hold on e (Scatter Shot, the pet's Intimidation stun, Wyvern Sting): ms left, 0 = none
    int32 HmHoldMs(Ctx& c, Unit* e, bool& sleep)
    {
        Player* bot = c.bot;
        int32 best = 0;
        sleep = false;
        if (uint32 sc = Rank(c, H_SCATTER))
            if (Aura* a = e->GetAura(sc, bot->GetGUID()))
                best = std::max(best, a->GetDuration());
        if (Aura* a = e->GetAura(HM_INTIM_STUN))
            if (Pet* pet = bot->GetPet())
                if (a->GetCasterGUID() == pet->GetGUID() || a->GetCasterGUID() == bot->GetGUID())
                    best = std::max(best, a->GetDuration());
        if (uint32 wy = Rank(c, HM_WYVERN))
            if (Aura* a = e->GetAura(wy, bot->GetGUID()))
                if (a->GetDuration() > best)
                {
                    best = a->GetDuration();
                    sleep = true;
                }
        return best;
    }

    bool HmPetOk(Player* bot)
    {
        Pet* pet = bot->GetPet();
        return pet && pet->IsAlive() && !Controlled(pet) && pet->GetDistance(bot) < 40.0f;
    }

    // HM_NORAPTOR: an escape / hold is still ready - keep running instead of standing in melee
    bool HmEscapeLeft(Ctx& c, Kit const& k, Player* m)
    {
        Player* bot = c.bot;
        if (k.escape && !Rooted(bot) && !OnCd(bot, Rank(c, k.escape)))
            return true;
        if (k.freedomSelf && HmPetOk(bot) && !OnCd(bot, Rank(c, k.freedomSelf)))
            return true;
        uint32 const sc = Rank(c, H_SCATTER);
        if (sc && !OnCd(bot, sc) && BtPvp::DrAllows(m, sc))
            return true;
        if (HmPetOk(bot) && !OnCd(bot, Rank(c, HM_INTIM)))
            return true;
        uint32 const wy = Rank(c, HM_WYVERN);
        return wy && !OnCd(bot, wy) && BtPvp::DrAllows(m, wy);
    }

    // HM_PET: the unit the pet attacks instead of the shot target (the melee on us), or nullptr
    Unit* HmPetPeel(Ctx& c, Player* onMe)
    {
        if (!HunterVm(c, HM_PET) || !onMe || PhysImmune(onMe) || InBreakableCc(onMe) || Dist(c.bot, onMe) > 8.0f)
            return nullptr;
        return onMe;
    }

    // HM_PET: the pet's own root / stun on the melee on us, BM Intimidation (off-GCD; never ends the tick)
    void HmPetCc(Ctx& c, Player* m)
    {
        Player* bot = c.bot;
        Pet* pet = bot->GetPet();
        if (!m || !pet || !pet->IsAlive() || Controlled(pet) || Controlled(m) || Rooted(m) || InBreakableCc(m) ||
            PhysImmune(m) || Dist(bot, m) > 8.0f || pet->GetCurrentSpell(CURRENT_GENERIC_SPELL))
            return;
        // Pin (crab), Web (spider), Venom Web Spray (silithid), Sonic Blast (bat): every rank, highest first
        static uint32 const PET_CC[] = {53548, 53547, 53546, 53545, 53544, 50245, 4167,  55509, 55508, 55507,
                                        55506, 55505, 54706, 53568, 53567, 53566, 53565, 53564, 50519};
        for (uint32 id : PET_CC)
            if (pet->HasSpell(id) && !pet->HasSpellCooldown(id))
            {
                if (BtPetCast(c, pet, m, id, false) == SPELL_CAST_OK)
                {
                    Act(c, "pet cc (melee on us)");
                    return;
                }
                break;
            }
        if (Rank(c, HM_INTIM) && pet->GetDistance(m) < 6.0f && !m->HasAuraType(SPELL_AURA_MOD_STUN) &&
            BtPvp::DrAllows(m, Rank(c, HM_INTIM)) && Hp(bot) < 90.0f)
            Cast(c, bot, HM_INTIM, "intimidation (peel)", true);
    }

    // HM_DETER: health ring (one sample per 500 ms) and the drop over the last 3 s
    float HmHpDrop(Ctx& c)
    {
        BotState& s = *c.s;
        float const hp = Hp(c.bot);
        if (!s.hmHpMs || c.now - s.hmHpMs > 5000)
        {
            for (float& v : s.hmHp)
                v = hp;
            s.hmHpMs = c.now;
        }
        else if (c.now - s.hmHpMs >= 500)
        {
            s.hmHpI = uint8((s.hmHpI + 1) % 6);
            s.hmHp[s.hmHpI] = hp;
            s.hmHpMs = c.now;
        }
        float hi = hp;
        for (float v : s.hmHp)
            hi = std::max(hi, v);
        return hi - hp;
    }

    bool HmDeter(Ctx& c, Kit const& k, Player* onMe, float drop)
    {
        Player* bot = c.bot;
        uint32 const det = Rank(c, k.immune);
        if (!det || bot->HasAura(det) || OnCd(bot, det))
            return false;
        Player* m = MeleeOn(c, bot, 6.0f);
        if (!m && onMe && Dist(bot, onMe) <= 6.0f)
            m = onMe;
        if (!m || PhysImmune(m))
            return false;
        float const hp = Hp(bot);
        bool const burst = drop >= 18.0f && hp < 80.0f;
        bool const afterCc = c.s->ctrlEndMs && c.now - c.s->ctrlEndMs < 1500 && hp < 75.0f;
        if (!burst && !afterCc)
            return false;
        if (Cast(c, bot, k.immune, burst ? "deterrence (melee burst on us)" : "deterrence (out of the stun)", true))
        {
            c.s->kiteUntil = c.now + 5000;
            return true;
        }
        return false;
    }

    // HM_CHAIN: hold -> out -> Freezing Arrow / Trap
    bool HmChain(Ctx& c, Kit const& k, Player* tgt, Player* onMe)
    {
        Player* bot = c.bot;
        // 1. a melee in our hold: nothing of ours on it, out of its reach, then the long CC
        for (Player* e : c.enemies)
        {
            if (!IsMeleeP(e) || Dist(bot, e) > 20.0f)
                continue;
            bool sleep = false;
            int32 const left = HmHoldMs(c, e, sleep);
            if (left <= 0)
                continue;
            bool const stun = e->HasAura(HM_INTIM_STUN);
            if (Pet* pet = bot->GetPet())
                if (pet->GetVictim() == e && !stun)
                    PetAttack(c, tgt && tgt != e && !InBreakableCc(tgt) ? tgt : nullptr);
            if (Spell* ar = bot->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL))
                if (ar->m_targets.GetUnitTarget() == e && !stun)
                    bot->InterruptSpell(CURRENT_AUTOREPEAT_SPELL);
            float const d = Dist(bot, e);
            uint32 const fa = Rank(c, H_FREEZEARROW);
            bool const longOk = !sleep && left > 300 && !DamageImmune(e) && fa && BtPvp::DrAllows(e, fa);
            // (CastSpell refuses it inside a minimum range - then the step out below)
            if (longOk && Ready(c, fa) && CastAt(c, e, H_FREEZEARROW, "freezing arrow (melee in our hold)"))
            {
                PetAttack(c, tgt && tgt != e && !InBreakableCc(tgt) ? tgt : nullptr);
                return true;
            }
            if (d >= 9.0f)
                continue;
            float lf = 0.0f;
            if (left > 600 && !Rooted(bot) && k.escape && Ready(c, Rank(c, k.escape)) && LeapFacing(c, e, lf))
            {
                if (MovingNow(bot))
                    StopMove(c);
                bot->SetOrientation(lf);
                bot->SetFacingTo(lf);
                if (Cast(c, bot, k.escape, "disengage (out of the hold)"))
                    return true;
            }
            if (Slowed(bot) && k.freedomSelf && HmPetOk(bot) &&
                Cast(c, bot, k.freedomSelf, "master's call (out of the hold)", true))
                return true;
            uint32 const ft = Rank(c, HM_FTRAP);
            if (longOk && d <= 3.5f && left > 800 && ft && Ready(c, ft) &&
                Cast(c, bot, HM_FTRAP, "freezing trap (feet, melee in our hold)"))
                return true;
            float x, y, z;
            if (!Rooted(bot) && AwayPoint(c, e, 8.0f, c.healer && c.healer != bot ? c.healer : nullptr, x, y, z))
            {
                if (bot->GetVictim() == e)
                    bot->AttackStop();
                MoveTo(c, x, y, z, "step out (melee in our hold)");
                return true;
            }
        }
        // 2. start it on the melee on us
        if (!onMe || Controlled(onMe) || InBreakableCc(onMe) || PhysImmune(onMe) || DamageImmune(onMe) ||
            onMe->HasAura(A_BLADESTORM) || Dist(bot, onMe) > 8.0f)
            return false;
        if (tgt && tgt != onMe && Hp(tgt) < 25.0f && Hp(bot) > 50.0f)
            return false;  // the kill comes first
        uint32 const fa = Rank(c, H_FREEZEARROW);
        uint32 const ft = Rank(c, HM_FTRAP);
        bool const longNext = (fa && !OnCd(bot, fa) && BtPvp::DrAllows(onMe, fa)) || (ft && !OnCd(bot, ft));
        bool const escNext = (k.escape && !OnCd(bot, Rank(c, k.escape))) ||
                             (k.freedomSelf && HmPetOk(bot) && !OnCd(bot, Rank(c, k.freedomSelf)));
        if (!longNext && !(Hp(bot) < 55.0f && escNext))
            return false;
        bool const dot = HmTeamDotOn(c, onMe);
        uint32 const sc = Rank(c, H_SCATTER);
        if (sc && !dot && BtPvp::DrAllows(onMe, sc) &&
            Cast(c, onMe, H_SCATTER, "scatter shot (melee on us, trap next)"))
        {
            PetAttack(c, tgt && tgt != onMe && !InBreakableCc(tgt) ? tgt : nullptr);
            return true;
        }
        // BM: Intimidation (the pet must reach it first; the stun does not break on damage)
        if (uint32 im = Rank(c, HM_INTIM))
            if (Pet* pet = bot->GetPet())
                if (pet->IsAlive() && !Controlled(pet) && !OnCd(bot, im) && BtPvp::DrAllows(onMe, im) &&
                    !onMe->HasAuraType(SPELL_AURA_MOD_STUN))
                {
                    if (pet->GetDistance(onMe) < 6.0f)
                    {
                        if (Cast(c, bot, HM_INTIM, "intimidation (melee on us, trap next)", true))
                            return true;
                    }
                    else
                        PetAttack(c, onMe);
                }
        // SV: Wyvern Sting (a sleep: walk out, it ends in a damage over time)
        uint32 const wy = Rank(c, HM_WYVERN);
        if (wy && !dot && BtPvp::DrAllows(onMe, wy) && Cast(c, onMe, HM_WYVERN, "wyvern sting (melee on us)"))
        {
            PetAttack(c, tgt && tgt != onMe && !InBreakableCc(tgt) ? tgt : nullptr);
            return true;
        }
        return false;
    }

    // HM_FREE: snared with a melee on us - Master's Call, then the step away
    bool HmFree(Ctx& c, Kit const& k, Player* onMe)
    {
        Player* bot = c.bot;
        if (!onMe || Controlled(onMe) || PhysImmune(onMe))
            return false;
        float const d = Dist(bot, onMe);
        if (d > 8.0f)
            return false;
        if (Slowed(bot))
        {
            if (k.freedomSelf && HmPetOk(bot) && Cast(c, bot, k.freedomSelf, "master's call self (melee on us)", true))
                return true;
            return false;  // (could not: Wing Clip / Disengage as before)
        }
        bool const immuneUp = k.immune && bot->HasAura(Rank(c, k.immune));
        bool const noSnare = SnareImmune(onMe);
        bool clipOn = false;
        if (k.slowMelee)
            if (Aura* wc = onMe->GetAura(Rank(c, k.slowMelee), bot->GetGUID()))
                clipOn = wc->GetDuration() > 2000;
        if (!immuneUp && d <= 5.0f && k.slowMelee && !noSnare && !clipOn && !Slowed(onMe) &&
            Cast(c, onMe, k.slowMelee, "wing clip (step away)"))
            return true;
        float lf = 0.0f;
        if (k.escape && d <= 6.0f && !Rooted(bot) && (Slowed(onMe) || clipOn || noSnare || Hp(bot) < 50.0f) &&
            Ready(c, Rank(c, k.escape)) && LeapFacing(c, onMe, lf))
        {
            // Frost Trap first (it lands under the melee as we leap)
            if (k.slowAoe && d <= 5.0f && !noSnare && Cast(c, bot, k.slowAoe, "frost trap (then disengage)"))
                return true;
            if (MovingNow(bot))
                StopMove(c);
            bot->SetOrientation(lf);
            bot->SetFacingTo(lf);
            if (Cast(c, bot, k.escape, "disengage (free, melee on us)"))
            {
                c.s->kiteUntil = c.now + 2500;
                return true;
            }
        }
        return false;
    }

    // HM_FLARE (arena)
    bool HmFlare(Ctx& c)
    {
        Player* bot = c.bot;
        uint32 const fl = Rank(c, HM_FLARE_ID);
        if (!fl || !Ready(c, fl) || !c.bg || !c.bg->isArena() || c.bg->GetStatus() != STATUS_IN_PROGRESS)
            return false;
        for (Ctx::Ghost const& g : c.hidden)
        {
            if (!g.p->IsAlive() || !g.p->HasStealthAura() || g.age > 3000 || bot->GetDistance(g.x, g.y, g.z) > 29.0f)
                continue;
            if (bot->CastSpell(g.x, g.y, g.z, fl, false) == SPELL_CAST_OK)
            {
                Act(c, "flare (stealth enemy vanished)");
                return true;
            }
        }
        TeamId const foe = bot->GetBgTeamId() == TEAM_ALLIANCE ? TEAM_HORDE : TEAM_ALLIANCE;
        if (c.bg->GetAlivePlayersCountByTeam(foe) <= c.enemies.size() + c.hidden.size())
            return false;
        // not once it opened on one of us (a melee in reach of a teammate is seen anyway)
        for (Player* a : c.allies)
            if (MeleeOn(c, a, 8.0f))
                return false;
        float x = bot->GetPositionX(), y = bot->GetPositionY(), z = bot->GetPositionZ();
        if (c.healer && c.healer != bot && Dist(bot, c.healer) <= 16.0f)
        {
            x = (x + c.healer->GetPositionX()) * 0.5f;
            y = (y + c.healer->GetPositionY()) * 0.5f;
            z = (z + c.healer->GetPositionZ()) * 0.5f;
        }
        if (bot->CastSpell(x, y, z, fl, false) == SPELL_CAST_OK)
        {
            Act(c, "flare (stealth opener)");
            return true;
        }
        return false;
    }

    bool HunterVsMelee(Ctx& c, Kit const& k, Player* tgt, Player* onMe, bool casting)
    {
        if (c.bot->getClass() != CLASS_HUNTER || Pm(c, PRM_HUNTER_VS_MELEE) < 0.5f)
            return false;
        float const drop = HmHpDrop(c);
        if (HunterVm(c, HM_DETER) && HmDeter(c, k, onMe, drop))
            return true;
        if (casting)
            return false;
        if (HunterVm(c, HM_CHAIN) && HmChain(c, k, tgt, onMe))
            return true;
        if (HunterVm(c, HM_FREE) && HmFree(c, k, onMe))
            return true;
        if (HunterVm(c, HM_PET))
            HmPetCc(c, onMe);
        return HunterVm(c, HM_FLARE) && HmFlare(c);
    }

    // hunter.melee (Params.h; all three hunter specs; 0 = the rules before; E:\WoW\build\HUNTER_MELEE_R1.md). Owner's
    // live arenas vs his rogue (11-23..26) and bench4 baseline: with a melee in reach the hunter either ran at Crippling
    // Poison speed with his back to it (HM_NORAPTOR: "an escape is left" although none of them could fire), or stood with
    // auto attack on and swung little: the 120 deg swing arc (core PlayerUpdates.cpp HasInArc(2pi/3)) is narrower than
    // the 144 deg MeleeOnTarget turns for, Raptor Strike was re-queued every tick (8 cancels a second), Mongoose Bite
    // and Counterattack were never cast. Retail 3.3.5: no ranged dead zone since 2.3 (warcraft.wiki.gg "Dead zone"), the
    // shots only fail inside melee range (core Spell::CheckRange: min range + GetMeleeRange), so a hunter in melee
    // range has his melee kit or nothing.
    //   HMM_FIGHT  a melee in reach that we cannot outrun (our run speed <= its own): fight it face to face, even while
    //              HM_NORAPTOR still sees an escape - the peel block runs first every tick and fires the escape the
    //              moment its own rule allows (Wing Clip -> Disengage, Master's Call when snared, Deterrence).
    //   HMM_SWING  the swing itself: turn into the 120 deg arc, Raptor Strike only when none is queued, Mongoose Bite
    //              (after a dodge), Counterattack (after a parry), Wing Clip kept up (the walk-out: a clipped melee is
    //              slower than an unsnared hunter), Kill Command with the pet on it.
    //   HMM_TRAP   Freezing Trap at our feet before Frost Trap (they share the cooldown) on the melee on us without our
    //              team's damage over time on it; then stop the swing and step out.
    //   HMM_FEIGN  Feign Death when low with Disengage and Deterrence down: the core stops every attack on us
    //              (CombatStop -> RemoveAllAttackers); we stand up at once and step out.
    enum : uint32 { HMM_FIGHT = 1, HMM_SWING = 2, HMM_TRAP = 4, HMM_FEIGN = 8 };
    enum : uint32 { HMM_MONGOOSE = 1495, HMM_COUNTER = 19306, HMM_FEIGN_ID = 5384 };
    inline bool HunterMm(Ctx& c, uint32 bit)
    {
        return c.bot->getClass() == CLASS_HUNTER && (uint32(Pm(c, PRM_HUNTER_MELEE)) & bit) != 0;
    }

    // HMM_TRAP: Freezing Trap at our feet on the melee on us (it walks into it; we step out)
    bool HmmFreezeFeet(Ctx& c, Player* m)
    {
        Player* bot = c.bot;
        uint32 const ft = Rank(c, HM_FTRAP);
        if (!ft || !Ready(c, ft) || !m || Dist(bot, m) > 3.5f || InBreakableCc(m) || Controlled(m) || DamageImmune(m) ||
            m->HasAura(A_BLADESTORM) || HmTeamDotOn(c, m) || !BtPvp::DrAllows(m, Rank(c, H_FREEZEARROW)) || Hp(m) < 25.0f)
            return false;
        if (!Cast(c, bot, HM_FTRAP, "freezing trap (feet, melee on us)"))
            return false;
        if (bot->GetVictim() == m)
            bot->AttackStop();
        if (Pet* pet = bot->GetPet())
            if (pet->GetVictim() == m)
                PetAttack(c, nullptr);
        c.s->kiteUntil = c.now + 3000;
        return true;
    }

    // HMM_FEIGN: drop the melee (low, the escapes spent)
    bool HmmFeign(Ctx& c, Kit const& k, Player* m)
    {
        Player* bot = c.bot;
        if (!m || Hp(bot) > 50.0f || Dist(bot, m) > 6.0f || Controlled(m))
            return false;
        if ((k.escape && !Rooted(bot) && Ready(c, Rank(c, k.escape))) || (k.immune && Ready(c, Rank(c, k.immune))) ||
            (k.immune && bot->HasAura(Rank(c, k.immune))))
            return false;
        uint32 const fd = Rank(c, HMM_FEIGN_ID);
        if (!fd || !Cast(c, bot, HMM_FEIGN_ID, "feign death (drop the melee)", true))
            return false;
        bot->RemoveAurasDueToSpell(fd);
        c.s->kiteUntil = c.now + 2000;
        return true;
    }

    // HMM_SWING: one tick of the melee fight on m - stand, face, swing; the melee kit on the GCD
    void HmmSwing(Ctx& c, Kit const& k, Player* m, bool casting, char const* why)
    {
        Player* bot = c.bot;
        if (MovingNow(bot) && c.s->moving)
            StopMove(c);
        MeleeOnTarget(c, m);
        // the swing needs m in the 120 deg front arc unless it stands inside our boundary radius
        if (!bot->IsWithinBoundaryRadius(m) && !bot->HasInArc(float(M_PI) * 0.55f, m))
            Face(bot, m);
        PetAttack(c, m);
        if (casting)
            return;
        if (Pet* pet = bot->GetPet())
            if (pet->IsAlive() && pet->GetDistance(m) < 8.0f)
                Cast(c, bot, H_KILLCMD, "kill command (melee fight)");
        if (Cast(c, m, HMM_MONGOOSE, "mongoose bite (melee fight)"))
            return;
        if (Rank(c, HMM_COUNTER) && Cast(c, m, HMM_COUNTER, "counterattack (melee fight)"))
            return;
        if (k.slowMelee && !SnareImmune(m) && !Rooted(m) && m->GetSpeedRate(MOVE_RUN) > 0.55f)
        {
            Aura* wc = m->GetAura(Rank(c, k.slowMelee), bot->GetGUID());
            if ((!wc || wc->GetDuration() < 1500) && Cast(c, m, k.slowMelee, "wing clip (melee fight)"))
                return;
        }
        if (k.meleeStrike && !bot->GetCurrentSpell(CURRENT_MELEE_SPELL))
            Cast(c, m, k.meleeStrike, why);
    }

    // team.healer_reach bit 1 (LSD_REVIEW.md section 2, Fable 2026-12-01). LSD vs Shadowplay, 22 replays: warlock and
    // Elemental stood at their spawn point all match, the enemy Resto shaman a median 64 yd away (within 30 yd in 4% of
    // the samples) - 0 Hex, 0 Fear, 0 Shadowfury and 0 kicks on him, 20 timeouts. Modelled on disc.burn_step
    // (RoleHealer.h): while the team is safe a ranged DPS walks to a spot inside the reach of its ready healer CC (kit
    // ccHealer in order, else its interrupt), nearest walk first, that
    //   - is in sight of that healer (which we must see now: no walk at a healer behind a pillar),
    //   - keeps our kill target in range and sight (the damage goes on from there),
    //   - is within 38 yd and in sight of our own healer (heals reach 40 yd; Cohesion.h and "to healer los" give us those
    //     38 yd while s.reachUntil runs),
    //   - has no free enemy melee within 10 yd.
    // The CC itself stays with the spec / team rules (Hex: shaman.team_hex, Fear: warlock.r2 bit 4 / team.kill_window,
    // kicks: the kick layer). Any ranged spec, both teams. true = a walk order is out.
    bool HealerReachStep(Ctx& c, Kit const& k, Player* tgt, Player* onMe, bool casting, float farR)
    {
        Player* bot = c.bot;
        BotState& s = *c.s;
        if (!(uint32(Pm(c, PRM_TEAM_HEALER_REACH)) & 1u) || !c.bg || !c.bg->isArena() || !tgt || onMe || casting ||
            s.st == St::Kite || s.st == St::MeleeContact || Rooted(bot) || c.enemies.size() < 2 ||
            int32(s.reachBlockUntil - c.now) > 0)
        {
            s.reachStart = 0;
            return false;
        }
        float const safe = Pm(c, PRM_TEAM_HEALER_REACH_HP);
        bool ok = true;
        for (Player* a : c.allies)
            if (Hp(a) < safe || (a != bot && IsHealerP(a) && Controlled(a)))
                ok = false;
        Player* eh = nullptr;
        uint32 healers = 0;
        for (Player* e : c.enemies)
        {
            if (!e->IsAlive())
                continue;
            if (IsMeleeP(e) && !Controlled(e) && Dist(bot, e) < 15.0f)
                ok = false;
            if (IsHealerP(e))
            {
                eh = e;
                ++healers;
            }
        }
        if (!ok || healers != 1 || eh == tgt || InBreakableCc(eh) || Controlled(eh) || DamageImmune(eh) || !Los(bot, eh))
        {
            s.reachStart = 0;
            return false;
        }
        // the first healer CC that is ready and that the healer's DR / immunities allow; else our interrupt
        float reach = 0.0f;
        for (uint32 first : {k.ccHealer[0], k.ccHealer[1], k.ccHealer[2], k.interrupt[0]})
        {
            if (!first)
                continue;
            uint32 const id = Rank(c, first);
            SpellInfo const* si = id ? sSpellMgr->GetSpellInfo(id) : nullptr;
            if (!si || !bot->HasSpell(id) || OnCd(bot, id))
                continue;
            if (first != k.interrupt[0] && (eh->IsImmunedToSpell(si, bot) || !BtPvp::DrAllows(eh, id)))
                continue;
            reach = si->GetMaxRange(false, bot);
            break;
        }
        if (reach < 8.0f)  // nothing ready (or a melee-range tool: not a walk for a ranged bot)
        {
            s.reachStart = 0;
            return false;
        }
        if (Dist(bot, eh) <= reach - 1.0f)
        {
            // in reach: hold here (the leash stays wide), the rotation and the CC rules run
            s.reachUntil = c.now + 4000;
            s.reachStart = 0;
            return false;
        }
        if (bot->GetDistance2d(eh) > 80.0f)
        {
            s.reachStart = 0;
            return false;
        }
        // a walk that does not arrive (the healer backs off, the spot keeps moving): give up for a while
        if (s.reachStart && c.now - s.reachStart > 7000)
        {
            s.reachStart = 0;
            s.reachBlockUntil = c.now + 8000;
            return false;
        }
        Player* h = c.healer && c.healer != bot ? c.healer : nullptr;
        float const ring = std::max(reach - 4.0f, 6.0f);
        float const base = std::atan2(bot->GetPositionY() - eh->GetPositionY(), bot->GetPositionX() - eh->GetPositionX());
        float bx = 0.0f, by = 0.0f, bz = 0.0f, bestWalk = 60.0f;
        for (float off : {0.0f, 0.3f, -0.3f, 0.6f, -0.6f, 0.9f, -0.9f, 1.2f, -1.2f, 1.5f, -1.5f})
        {
            float px = eh->GetPositionX() + ring * std::cos(base + off);
            float py = eh->GetPositionY() + ring * std::sin(base + off);
            float pz = bot->GetPositionZ();
            float const walk = bot->GetDistance2d(px, py);
            if (walk >= bestWalk || !PointOk(bot, px, py, pz) || !LosFromPoint(eh, px, py, pz))
                continue;
            if (tgt->GetDistance2d(px, py) > farR - 1.0f || !LosFromPoint(tgt, px, py, pz))
                continue;
            if (h && (h->GetDistance2d(px, py) > 38.0f || !LosFromPoint(h, px, py, pz)))
                continue;
            bool clear = true;
            for (Player* e : c.enemies)
                if (e->IsAlive() && IsMeleeP(e) && !Controlled(e) && e->GetDistance2d(px, py) < 10.0f)
                    clear = false;
            if (!clear)
                continue;
            bestWalk = walk;
            bx = px;
            by = py;
            bz = pz;
        }
        if (bestWalk >= 60.0f)
        {
            s.reachStart = 0;
            return false;
        }
        if (!s.reachStart)
            s.reachStart = c.now | 1;
        s.reachUntil = c.now + 4000;
        MoveTo(c, bx, by, bz, "step to healer reach");
        return true;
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
        // core.kite_victim (SPRIEST_R2.md): only a melee that is on us (its victim / its target is us) makes us kite.
        // Before: any free melee within 8 yd - a Shadow priest next to the warlock the melee trains ran for 10-18 s per
        // match and landed 0.2 Vampiric Touch / 0 Mind Blast (3v3 Aff+SP+RSham vs warrior+UH+HPal, 3-13).
        if (onMe && Pm(c, PRM_CORE_KITE_VICTIM) > 0.5f && onMe->GetVictim() != bot && onMe->GetTarget() != bot->GetGUID())
        {
            onMe = nullptr;
            float bd = 8.0f;
            for (Player* e : c.enemies)
                if (IsMeleeP(e) && !Controlled(e) && (e->GetVictim() == bot || e->GetTarget() == bot->GetGUID()) &&
                    Dist(e, bot) <= bd)
                {
                    bd = Dist(e, bot);
                    onMe = e;
                }
        }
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
        // hunter.vs_melee (HM_*): the anti-melee chain (hold -> out -> trap, Deterrence, Master's Call, Flare)
        if (HunterVsMelee(c, k, tgt, onMe, casting))
            return;
        Unit* const petPeel = HmPetPeel(c, onMe);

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
                // hunter.melee HMM_FEIGN: low, the escapes spent - drop the melee and step out
                if (HunterMm(c, HMM_FEIGN) && HmmFeign(c, k, onMe))
                    return;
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
                // hunter.melee HMM_TRAP: Freezing Trap at our feet first (shared cooldown with Frost Trap)
                if (HunterMm(c, HMM_TRAP) && d <= 5.0f && HmmFreezeFeet(c, onMe))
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
        // core.pillar_kite bit 1, rule A (PILLAR_KITE_DESIGN.md 2.3: first melee contact came 13.5 yd from a pillar, 6-9%
        // within 10 yd of one): no melee within 12 yd - take the best ring spot of the nearest pillar (sight of the kill
        // target, hidden from the enemy healer / ranged, near our healer, not on the other DPS), instants on the way
        if ((uint32(Pm(c, PRM_CORE_PILLAR_KITE)) & 1u) && s.st == St::Ranged && tgt && !casting && !Rooted(bot) &&
            c.bg && c.bg->isArena() && !MeleeOn(c, bot, 12.0f))
        {
            struct PkMem
            {
                uint32 pickMs = 0;
                float x = 0, y = 0, z = 0;
                bool go = false;
            };
            thread_local std::unordered_map<uint64, PkMem> pkm;
            PkMem& pm = pkm[bot->GetGUID().GetRawValue()];
            bool closeMelee = false;
            for (Player* e : c.enemies)
                if (IsMeleeP(e) && !Controlled(e) && Dist(e, bot) < 12.0f)
                    closeMelee = true;
            if (!closeMelee)
            {
                if (c.now - pm.pickMs > 2000)
                {
                    pm.pickMs = c.now;
                    pm.go = PkAnchorPoint(c, tgt, pm.x, pm.y, pm.z);
                }
                if (pm.go && bot->GetDistance2d(pm.x, pm.y) > 1.5f)
                {
                    if (sp.Rotation && sp.Rotation(c, tgt, mana, true))
                        return;
                    MoveTo(c, pm.x, pm.y, pm.z, "anchor (pillar)");
                    return;
                }
                pm.go = false;
            }
        }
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
                if (HunterMm(c, HMM_SWING) && !InBreakableCc(onMe))
                {
                    HmmSwing(c, k, onMe, casting, "raptor strike (rooted)");
                    return;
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
                // core.pillar_kite bit 2: the pillar broke its sight and it is 8+ yd away - stop and cast
                if (run && (uint32(Pm(c, PRM_CORE_PILLAR_KITE)) & 2u) && c.now >= s.kiteUntil && d > 8.0f && !Los(onMe, bot))
                    run = false;
                // core.pillar_kite bit 4, rule C (PILLAR_KITE_DESIGN.md 2.5, Fable 2026-11-29: the melee was back within
                // 5 yd for 79% of the priest's kite time and as fast or faster for 92%; snared in 70-82% of melee uptime):
                // a melee on us that we cannot outrun and no gap = no run; stand and cast the full rotation (the peel /
                // escape layer above ran first). Hunters keep their own melee rules (dead zone).
                if (run && (uint32(Pm(c, PRM_CORE_PILLAR_KITE)) & 4u) && bot->getClass() != CLASS_HUNTER && d <= 6.0f &&
                    c.now >= s.kiteUntil && !immuneUp)
                {
                    bool const canOutrun = !Rooted(bot) && (Controlled(onMe) || Rooted(onMe) ||
                                                            bot->GetSpeedRate(MOVE_RUN) > onMe->GetSpeedRate(MOVE_RUN) + 0.02f);
                    bool const hasGap = d >= 8.0f || !Los(onMe, bot);
                    if (!canOutrun && !hasGap)
                    {
                        run = false;
                        s.kiteRun = false;
                        Act(c, "stand (cannot outrun)");
                    }
                }
                // hunter.r1 HR_DETFACE: Deterrence works from the front only. A melee next to us that is at least as fast
                // as we are hits our back all the way - stand and face it for these 5 s (no attack possible anyway).
                // (hunter.vs_melee HM_DETER: the same)
                if (immuneUp && (HunterR1(c, HR_DETFACE) || HunterVm(c, HM_DETER)) && d <= 7.0f && !Rooted(onMe) &&
                    !Controlled(onMe) &&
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
                // (hunter.melee HMM_FIGHT: also while HM_NORAPTOR sees an escape left - the peel block fires it when it can)
                bool const hmmFight = HunterMm(c, HMM_FIGHT);
                if (run && (HunterV2(c, HF_MELEE) || hmmFight) && d <= 5.5f && !Rooted(onMe) && !Controlled(onMe) && !immuneUp &&
                    !PhysImmune(onMe) && !InBreakableCc(onMe) && bot->GetSpeedRate(MOVE_RUN) <= onMe->GetSpeedRate(MOVE_RUN) + 0.02f &&
                    (hmmFight || !(HunterVm(c, HM_NORAPTOR) && HmEscapeLeft(c, k, onMe))) && !(hmmFight && c.now < s.kiteUntil))
                {
                    if (HunterMm(c, HMM_SWING))
                    {
                        HmmSwing(c, k, onMe, casting, "raptor strike (melee fight)");
                        return;
                    }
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
                    if (shotT || petPeel)
                        PetAttack(c, petPeel ? petPeel : shotT);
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
                    // mage.peel bit 8 (Core.h HealerKitePoint): drag the melee toward our healer, in her sight
                    // core.kite_to_healer (night 2026-11-27: the trained Shadow priest / warlock died 17-21 yd from our healer,
                    // 81% of its last 10 s kiting away): every ranged DPS kites toward our healer, in her sight
                    // core.pillar_kite bit 2, rule B (PILLAR_KITE_DESIGN.md 2.4: a pillar came between us and the chaser in
                    // ~1% of kite episodes - AwayPoint / HealerKitePoint need sight of the point, so a spot behind a pillar
                    // was never picked): when the kite can work (we are faster / it is held, or there is a gap), orbit the
                    // nearest pillar away from the chaser
                    if ((uint32(Pm(c, PRM_CORE_PILLAR_KITE)) & 2u) && !Rooted(bot))
                    {
                        bool const canOutrun = Controlled(onMe) || Rooted(onMe) ||
                                               bot->GetSpeedRate(MOVE_RUN) > onMe->GetSpeedRate(MOVE_RUN) + 0.02f;
                        bool const hasGap = d >= 8.0f || !Los(onMe, bot);
                        if ((canOutrun || hasGap) && PkOrbitPoint(c, onMe, x, y, z))
                        {
                            MoveTo(c, x, y, z, "kite (pillar)");
                            return;
                        }
                    }
                    bool const mageKite = bot->getClass() == CLASS_MAGE && (uint32(Pm(c, PRM_MAGE_PEEL)) & 8u);
                    if ((mageKite || Pm(c, PRM_CORE_KITE_TO_HEALER) > 0.5f) && c.healer && c.healer != bot &&
                        HealerKitePoint(c, onMe, c.healer, 8.0f, x, y, z, mageKite ? Pm(c, PRM_MAGE_PEEL_KITE_MIN) : 0.0f))
                    {
                        MoveTo(c, x, y, z, "kite (to healer)");
                        return;
                    }
                    if (AwayPoint(c, onMe, 8.0f, c.healer && c.healer != bot ? c.healer : nullptr, x, y, z))
                    {
                        MoveTo(c, x, y, z, "kite");
                        return;
                    }
                    // cornered: fight where we stand
                    if (HunterMm(c, HMM_SWING) && !InBreakableCc(onMe) && d <= 5.5f)
                    {
                        HmmSwing(c, k, onMe, casting, "raptor strike (cornered)");
                        return;
                    }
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

        PetAttack(c, petPeel ? petPeel : tgt);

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
            // warlock.circle_r bit 4 (Fable 2026-11-30, won vs lost: 5 s after contact the warlock was over 40 yd from his
            // circle in 534 of 701 Disc-team matches - teleport within 30 s 31% vs 64% at 25-40 yd, and an early
            // teleport won 43% vs 23%): vs a priest healer and a live melee, "to range" does not carry us past 34 yd of
            // our circle (Teleport reaches 40 yd) while Teleport is ready - another enemy in range is cast at instead,
            // or we step back toward the circle
            if (bot->getClass() == CLASS_WARLOCK && c.bg && c.bg->isArena() && (uint32(Pm(c, PRM_WARLOCK_CIRCLE_R)) & 4u) &&
                bot->HasAura(62388) && !bot->HasSpellCooldown(48020))
                if (GameObject* gc = bot->GetGameObject(48018))
                {
                    bool priestHeal = false, melee = false;
                    for (Player* e : c.enemies)
                    {
                        if (!e->IsAlive())
                            continue;
                        priestHeal |= IsHealerP(e) && e->getClass() == CLASS_PRIEST;
                        melee |= IsMeleeP(e);
                    }
                    float const dc = bot->GetDistance(gc);
                    if (priestHeal && melee && dc >= 30.0f && tgt->GetDistance(gc) > dc)
                    {
                        for (Player* e : c.enemies)
                            if (e != tgt && e->IsAlive() && Dist(bot, e) <= farR && Los(bot, e) && !InBreakableCc(e) &&
                                !DamageImmune(e) && sp.Rotation && sp.Rotation(c, e, mana, false))
                                return;
                        if (dc > 34.0f)
                        {
                            MoveTo(c, gc->GetPositionX(), gc->GetPositionY(), gc->GetPositionZ(), "leash to circle");
                            return;
                        }
                        Act(c, "hold (circle leash)");
                        return;
                    }
                }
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
        // core.deadzone_hunter_only (night 2026-11-28: the Affliction warlock stepped "out of dead zone" 95 times inside
        // 86 gaps of its Unstable Affliction on the kill target): only a hunter has a minimum range in 3.3.5 (Auto Shot /
        // Steady Shot 5 yd); every caster fights next to its target
        bool const casterNoDz = bot->getClass() != CLASS_HUNTER && Pm(c, PRM_CORE_DEADZONE_HUNTER_ONLY) > 0.5f;
        if (dt < 6.0f && !onMe && s.st != St::MeleeContact && !mageStunWin && !shamNoDz && !casterNoDz)
        {
            // target is a non-melee too close for the ranged attack: step out
            float x, y, z;
            if (AwayPoint(c, tgt, 6.0f, nullptr, x, y, z))
            {
                MoveTo(c, x, y, z, "out of dead zone");
                return;
            }
        }
        // team.healer_reach bit 1: step into reach of the free enemy healer (above)
        if (HealerReachStep(c, k, tgt, onMe, casting, farR))
            return;
        if (c.healer && c.healer != bot &&
            (Dist(bot, c.healer) > (int32(s.reachUntil - c.now) > 0 ? 39.0f : 35.0f) || !Los(bot, c.healer)) && !onMe)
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
            {
                // ele.r1 ER1_EM: Elemental Mastery is not an opener burst (live55 baseline: 6 of 8 went out at 6 s, before
                // the first hit, its instant waited 11 s for a Lava Burst) - SpecShamanEle.h pairs it with Lava Burst
                if (b && c.s->tab == 0 && (ShamDpsR1(c) & ER1_EM))
                    continue;
                if (b && !(HunterR3(c, H3_PS) && tgt->HasAura(P_PAINSUP)) && Cast(c, bot, b, "rapid fire"))
                    return;
            }
        if (sp.Rotation && sp.Rotation(c, tgt, mana, false))
            return;
        // cast-time filler only when nothing can reach / interrupt us
        if (sp.Filler && !pressured && !MeleeOn(c, bot, 15.0f) && !InterruptThreat(c, 1600) && !MovingNow(bot) &&
            sp.Filler(c, tgt))
            return;
    }
}  // namespace BrainImpl
