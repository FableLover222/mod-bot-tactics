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
            for (uint32 id : k.interrupt)
                if (id && Cast(c, e, id, what, true))
                    return true;
        }
        return false;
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
        if (k.reset && onMe && OnCd(bot, Rank(c, k.immune)) && OnCd(bot, Rank(c, k.escape)) && OnCd(bot, Rank(c, k.ccShort)) &&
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
            if (k.slowRanged && !Slowed(onHealer) && !onHealer->HasAura(A_HOF) && Cast(c, onHealer, k.slowRanged, "concussive shot peel"))
                return;
        }
        if (!casting && TeamTick(c, k))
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
            if (!immuneUp)
            {
                // contact only to land the melee snare, then escape and kite
                if (k.slowMelee && d <= 5.0f && !slowed && Cast(c, onMe, k.slowMelee, "wing clip"))
                    return;
                if (k.slowRanged && !slowed && d > 5.5f && Cast(c, onMe, k.slowRanged, "concussive shot self-peel"))
                    return;
                if (k.slowAoe && d <= 5.0f && Cast(c, bot, k.slowAoe, "frost trap"))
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
                if (k.escape && d <= 6.0f && (slowed || nMelee >= 2) && !Rooted(bot) && Ready(c, Rank(c, k.escape)) &&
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
                if (k.freedomSelf && Slowed(bot) && d <= 6.0f && Cast(c, bot, k.freedomSelf, "master's call self"))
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
                if (d < 10.0f || c.now < s.kiteUntil || (meleeFree && d < 14.0f))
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

        // Ranged positioning: in range + LOS of the target, healer in LOS / range.
        float dt = Dist(bot, tgt);
        bool losT = Los(bot, tgt);
        if (s.st != St::Kite && (dt > 33.0f || !losT))
        {
            MoveTo(c, tgt->GetPositionX(), tgt->GetPositionY(), tgt->GetPositionZ(), "to range/los");
            return;
        }
        if (dt < 6.0f && !onMe && s.st != St::MeleeContact)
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
        if (!pressured && !Rooted(bot))
            for (uint32 b : k.burst)
                if (b && Cast(c, bot, b, "rapid fire"))
                    return;
        if (sp.Rotation && sp.Rotation(c, tgt, mana, false))
            return;
        // cast-time filler only when nothing can reach / interrupt us
        if (sp.Filler && !pressured && !MeleeOn(c, bot, 15.0f) && !InterruptThreat(c, 1600) && !MovingNow(bot) &&
            sp.Filler(c, tgt))
            return;
    }
}  // namespace BrainImpl
