/*
 * mod-bot-tactics - PvP brain: HEALER role layer (Disc priest today).
 *
 * Owns: cancelling a cast that is about to be interrupted (a cast of the spec's bait school is let through: the
 * fake cast), heal-target choice, state (Heal / SelfSurvive / LosBreak / Reposition), movement (proactive pillar
 * spot, pillar to pillar when trained, LOS break vs a caster, run to the partner, keep distance from a slowed melee),
 * the interrupt-aware cast gate, walking into range of an immunity break, and the "team is safe" gate for damage.
 * The spec supplies its emergency instants, heals, utility and damage.
 */

namespace BrainImpl
{
    struct HealerSpec
    {
        Kit const* kit;
        uint32 baitSchoolMask;  // a cast of this school is the bait (fake cast): never cancelled for an interrupt
        // instants before movement (saves, shields, peels, dispels, bait); true = used the GCD
        bool (*Emergency)(Ctx& c, Player* low, Player* onMe, Player* partner);
        // heals (and the no-empty-GCD filler while trained); wantStill = we are standing (cast-time heals ok)
        bool (*Heal)(Ctx& c, Player* low, Player* onMe, Player* partner, bool wantStill);
        // utility while healthy (enemy buff dispel, self buffs, mana)
        bool (*Utility)(Ctx& c, Player* low, Player* partner, Player* dt);
        // damage when the team is safe
        bool (*Damage)(Ctx& c, Player* dt, float lh, bool wantStill);
    };

    bool CastSafe(Ctx& c, uint32 castMs)
    {
        // healer.kick_trade: the kick is taken (or we are immune to it) - see HealerTick
        if (c.now < c.s->kickTradeUntil)
            return true;
        // a melee next to us whose interrupt is on cooldown cannot stop the cast: heal through it
        // (mg.mode bit 1, MindGames.h: a ready kick rolls real / fake / hold)
        return !MgThreat(c, InterruptThreat(c, castMs, true), castMs, true);  // v122: melee kicks only
    }

    // v124: an enemy with an offensive cooldown up (Recklessness, Death Wish, Bladestorm, Avenging Wrath, Adrenaline
    // Rush, Shadow Dance, Killing Spree, Berserk, Unholy Frenzy, Rapid Fire, Icy Veins, Arcane Power, Bloodlust /
    // Heroism, Metamorphosis)
    bool EnemyBursting(Unit* e)
    {
        static uint32 const ids[] = {1719, 12292, 46924, 31884, 13750, 51713, 51690, 50334, 49016, 3045, 12472, 12042,
                                     2825, 32182, 47241};
        for (uint32 id : ids)
            if (e->HasAura(id))
                return true;
        return false;
    }

    bool DiscPressHold(Ctx& c);  // SpecPriestDisc.h, disc.press bit 1 (TEAM3V3_PURE_BLUE_R1): no wand / offense walk under team pressure

    // v118: wand (Shoot) on t while standing with nothing else to cast. Any later cast cancels it (a wand auto-repeat
    // is broken by every other spell), so heals keep priority. Needs a wand in the ranged slot.
    bool WandShot(Ctx& c, Unit* t)
    {
        Player* bot = c.bot;
        if (!t || !bot->HasSpell(P_WAND) || Casting(bot))
            return false;
        if (SpellImmune(c, t))  // a wand shot into Cloak of Shadows is resisted: stop the auto-repeat on it
        {
            Spell* ar = bot->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL);
            if (ar && ar->m_targets.GetUnitTarget() == t)
                bot->InterruptSpell(CURRENT_AUTOREPEAT_SPELL);
            return false;
        }
        Item* w = bot->GetWeaponForAttack(RANGED_ATTACK, true);
        if (!w || w->GetTemplate()->SubClass != ITEM_SUBCLASS_WEAPON_WAND)
            return false;
        Spell* cur = bot->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL);
        if (cur && cur->m_targets.GetUnitTarget() == t)
            return true;
        if (cur)
            bot->InterruptSpell(CURRENT_AUTOREPEAT_SPELL);
        if (MovingNow(bot) || Dist(bot, t) > 29.0f || !Los(bot, t))
            return false;
        if (!bot->HasInArc(float(M_PI) * 0.8f, t))
            Face(bot, t);
        bot->SetSelection(t->GetGUID());
        if (bot->CastSpell(t, P_WAND, false) == SPELL_CAST_OK)
        {
            Act(c, "wand");
            return true;
        }
        return false;
    }

    // an enemy melee in a fear with > 2.5 s left within r (MeleeOn skips controlled enemies)
    Player* FearedMeleeNear(Ctx& c, float r)
    {
        for (Player* e : c.enemies)
            if (IsMeleeP(e) && e->HasAuraType(SPELL_AURA_MOD_FEAR) && HardCcLeft(e) > 2500 && Dist(c.bot, e) < r)
                return e;
        return nullptr;
    }

    // Healer positioning score of a point (lower = better): keep LOS / range to our partner, break LOS to enemy
    // casters and the enemy healer (pillar play), stay out of enemy melee reach, short walk. trained = a melee is on
    // us: points that do not gain distance from it are penalised, the enemy healer's LOS weighs more (its melee
    // follows us out of its heals).
    float SpotScore(Ctx& c, Player* partner, Player* trainer, float x, float y, float z, float walk)
    {
        float sc = walk * 0.35f;
        if (partner && partner != c.bot)
        {
            if (!LosFromPoint(partner, x, y, z))
                sc += 30.0f;
            float dp = partner->GetDistance2d(x, y);
            if (dp > 28.0f)
                sc += 12.0f + (dp - 28.0f);
        }
        for (Player* e : c.enemies)
        {
            if (Controlled(e))
                continue;
            float de = e->GetDistance2d(x, y);
            if (IsMeleeP(e))
            {
                if (e == trainer)
                {
                    float now = Dist(c.bot, e);
                    if (de < now + 2.0f)
                        sc += 10.0f;
                }
                else if (de < 8.0f)
                    sc += 10.0f;
                continue;
            }
            if (de < 40.0f && LosFromPoint(e, x, y, z))
                sc += IsHealerP(e) ? (trainer ? 9.0f : 5.0f) : 7.0f;
        }
        return sc;
    }

    // Best nearby spot by SpotScore (4 / 8 / 12 yd rings); returns true when it beats staying put by `margin`.
    bool PillarSpot(Ctx& c, Player* partner, Player* trainer, float margin, float& ox, float& oy, float& oz)
    {
        Player* bot = c.bot;
        float cur = SpotScore(c, partner, trainer, bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), 0.0f);
        float best = cur;
        bool found = false;
        for (float r : {4.0f, 8.0f, 12.0f})
            for (int k = 0; k < 12; k += c.world ? 2 : 1)  // outside arenas: half the directions
            {
                float a = float(k) * float(M_PI) / 6.0f;
                float x = bot->GetPositionX() + std::cos(a) * r;
                float y = bot->GetPositionY() + std::sin(a) * r;
                float z;
                if (!PointOk(bot, x, y, z))
                    continue;
                float sc = SpotScore(c, partner, trainer, x, y, z, r);
                if (sc < best)
                {
                    best = sc;
                    ox = x;
                    oy = y;
                    oz = z;
                    found = true;
                }
            }
        return found && best + margin < cur;
    }

    // v141: we outnumber a lone healer (every visible enemy is a healer, none hidden, more of us alive). Its DPS is
    // dead and only damage ends the match. Before, our healer kept hiding behind pillars from the enemy healer and hit
    // it only with the team above 80-85%: DK + Holy paladin mirror, 5 of 16 matches timed out in this 2v1 with our
    // paladin at ~10 casts a minute; mage + Disc 2v1 endgames took 20-90 s.
    bool LastHealerLeft(Ctx& c)
    {
        // healer.unseen_fix (Druid R1): an arena enemy that is alive but was never seen (a rogue in stealth since the
        // gates) is in neither list, so vs rogue + healer every match began as "2v1 on the last healer": the healer walked
        // at the enemy priest for the first seconds (60 of 60 replays of 2026-11-21), a Resto druid left Tree of Life.
        if (Pm(c, PRM_HEALER_UNSEEN_FIX) > 0.5f && c.bg && c.bg->isArena() &&
            c.bg->GetAlivePlayersCountByTeam(c.bot->GetBgTeamId() == TEAM_ALLIANCE ? TEAM_HORDE : TEAM_ALLIANCE) >
                c.enemies.size() + c.hidden.size())
            return false;
        // TB_DRY (256): the 1v1 of two healers (both DPS dead): only the one that is ahead (HP, then mana) attacks, the other
        // stays on defence. (Both attacking lost 49-76 in the rogue mirror.)
        if (!c.world && (TeamBits(c) & 256u) && c.enemies.size() == 1 && c.allies.size() == 1 && IsHealerP(c.enemies[0]) &&
            c.hidden.empty())
        {
            Player* e = c.enemies[0];
            auto manaPct = [](Player* p) { return p->GetMaxPower(POWER_MANA) ? 100.0f * p->GetPower(POWER_MANA) / p->GetMaxPower(POWER_MANA) : 0.0f; };
            float dh = Hp(c.bot) - Hp(e);
            return dh > 2.0f || (dh >= -2.0f && manaPct(c.bot) >= manaPct(e));
        }
        if (c.enemies.empty() || !c.hidden.empty() || c.allies.size() <= c.enemies.size())
            return false;
        for (Player* e : c.enemies)
            if (!IsHealerP(e))
                return false;
        return true;
    }

    uint32 DiscTeamX(Ctx& c);  // SpecPriestDisc.h (TEMP Disc teammate arms)
    // SpecPriestDisc.h (Disc R2; each is false for every other spec and with its switch off)
    bool DiscGuardCancelCast(Ctx& c, Spell* cur);   // disc.guard bit 8: our damage cast gives way to the CC'd partner
    bool DiscRegenAbortChannel(Ctx& c, Spell* ch);  // disc.regen bit 1: the safe window of a Hymn of Hope ended
    bool DiscRegenHold(Ctx& c);                     // disc.regen bit 2: sitting with a drink (true = do nothing else)
    bool HolyRegenAbortChannel(Ctx& c, Spell* ch);  // SpecPriestHoly.h, hpriest.mana bit 4: the same for the Holy priest
    bool RDruJukeStop(Ctx& c, Spell* cur);          // SpecDruidResto.h, druid.resto bit 8: our fake Starfire has run its time

    void HealerTick(Ctx& c, HealerSpec const& sp)
    {
        Kit const& k = *sp.kit;
        Player* bot = c.bot;
        BotState& s = *c.s;
        Player* onMe = MeleeOn(c, bot, 7.0f);
        Player* partner = c.partner;

        // Cancel a cast that is about to be interrupted (enemy with a ready interrupt got in reach).
        // (a finished projectile cast - Smite / Holy Fire in the air, SPELL_STATE_DELAYED - is no cast: go on)
        Spell* cs = bot->GetCurrentSpell(CURRENT_GENERIC_SPELL);
        if (cs && cs->getState() != SPELL_STATE_DELAYED)
        {
            int32 left = cs->GetCastTimeRemaining();
            // a bait-school cast is the fake cast: let them kick it, it only locks that school
            bool bait = sp.baitSchoolMask && cs->GetSpellInfo()->GetSchoolMask() == sp.baitSchoolMask;
            // (shaman.resto4 bit 256: a Restoration shaman's Lava Burst is its bait - let the kick have it)
            if (bot->getClass() == CLASS_SHAMAN && (uint32(Pm(c, PRM_SHAMAN_RESTO4)) & 256u) &&
                cs->GetSpellInfo()->GetSchoolMask() == SPELL_SCHOOL_MASK_FIRE)
                bait = true;
            if (!bait && left > 250 && c.now >= s.kickTradeUntil &&
                MgThreat(c, InterruptThreat(c, uint32(left), true), uint32(left), true))  // (mg.mode bit 1: rolled casts run)
            {
                bot->InterruptSpell(CURRENT_GENERIC_SPELL);
                Act(c, "cancel cast (interrupt threat)");
            }
            else if (left > 400 && DiscGuardCancelCast(c, cs))
            {
                bot->InterruptSpell(CURRENT_GENERIC_SPELL);
                Act(c, "guard: cancel cast (ally cc'd)");
            }
            else if (RDruJukeStop(c, cs))
            {
                bot->InterruptSpell(CURRENT_GENERIC_SPELL);
                Act(c, "fake cast: stop (no interrupt came)");
            }
            else
                return;
        }
        if (Spell* ch = bot->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
        {
            // v114: a healing channel (Penance) is never cancelled - its first bolt already landed and every further one
            // is a heal; cancelling it on a melee with a ready interrupt left the priest with no heal at all in a duel
            // vs a warrior (matrix: Disc duel vs old Arms 0-16, 15k healing per round vs the old priest's 46k)
            if (!ch->GetSpellInfo()->IsPositive() && InterruptThreat(c, 600, true) && Hp(bot) > 30.0f)
            {
                bot->InterruptSpell(CURRENT_CHANNELED_SPELL);
                Act(c, "cancel channel (interrupt threat)");
            }
            else if (DiscRegenAbortChannel(c, ch))
            {
                bot->InterruptSpell(CURRENT_CHANNELED_SPELL);
                Act(c, "regen: hymn of hope cancelled (window over)");
            }
            else if (HolyRegenAbortChannel(c, ch))
            {
                bot->InterruptSpell(CURRENT_CHANNELED_SPELL);
                Act(c, "eco: hymn of hope cancelled (window over)");
            }
            else
                return;
        }
        if (DiscRegenHold(c))
            return;

        // heal target: lowest ally
        Player* low = bot;
        // (rogue-priest TEMP arm, Disc TX_TRIAGE 16384: only allies in range and line of sight - a heal at an ally
        // behind a wall fails and the next-lowest ally in sight got nothing)
        bool triage = bot->getClass() == CLASS_PRIEST && AiFactory::GetPlayerSpecTab(bot) == 0 && (DiscTeamX(c) & 16384u);
        bool const skipImmune = Pm(c, PRM_TEAM_HEAL_SKIP_IMMUNE) > 0.5f;
        for (Player* a : c.allies)
            if (Hp(a) < Hp(low) && (!triage || (Dist(bot, a) < 40.0f && Los(bot, a))) &&
                (a == bot || !skipImmune || !(a->HasAura(A_ICE_BLOCK) || a->HasAura(A_DIVINE_SHIELD))))
                low = a;
        float lh = Hp(low);
        Player* lastT = LastHealerLeft(c) ? DamageTarget(c) : nullptr;

        // healer.kick_trade (arena R1c). A melee with a ready kick next to the healer blocked every cast-time heal: the
        // cast was not started (CastSafe) or cancelled at once. Warrior + Holy paladin vs warrior + Disc 2026-11-21 with
        // the hpal.* mana switches on (32 matches, 3 wins): the warrior died at 39 s with the paladin at 60% mana, 4.2
        // "cancel cast (interrupt threat)" and 4.3 fake casts per match, 5.1 Flash of Light and 0.3 Holy Light on the
        // partner. Retail 3.3.5: Pummel / Kick / Mind Freeze have a 10 s cooldown and lock the school for 4-5 s - a kick
        // taken leaves about 6 s of free casting; Aura Mastery (Concentration Aura) and Divine Shield make the cast
        // uninterruptible. Bit 1: the lowest ally is below healer.kick_trade_hp and the kick has blocked us for 0.4 s:
        // cast through it.
        if (uint32 kt = uint32(Pm(c, PRM_HEALER_KICK_TRADE)); kt && !bot->duel && c.allies.size() > 1)
        {
            bool need = lh < Pm(c, PRM_HEALER_KICK_TRADE_HP);
            bool immune = bot->HasAura(A_DIVINE_SHIELD) || bot->HasAura(31821);
            Player* thr = (need && !immune) ? InterruptThreat(c, 1500, true) : nullptr;
            if (thr)
            {
                if (!s.kickDenySince)
                    s.kickDenySince = c.now;
            }
            else
                s.kickDenySince = 0;
            if (immune || ((kt & 1u) && thr && c.now - s.kickDenySince >= 400))
                s.kickTradeUntil = c.now + 3200;  // R1f: covers the whole cast - this block does not run while we cast, with 600 ms
                                                  // the cast was cancelled by our own interrupt rule 0.6 s in (295 Holy Lights
                                                  // started and cancelled in 32 Ret + Holy paladin matches, 0.2 landed per match)
        }

        // state ---------------------------------------------------------------------------------------
        Player* casterOnMe = nullptr;
        for (Player* e : c.enemies)
            if (!IsMeleeP(e) && !IsHealerP(e) && e->GetVictim() == bot && Dist(e, bot) < 40.0f && Los(e, bot))
                casterOnMe = e;
        if (onMe)
            SetState(c, St::SelfSurvive);
        else if (casterOnMe && Hp(bot) < Pm(c, PRM_HEALER_CASTER_MOVE_HP))
            SetState(c, St::LosBreak);
        // core.pillar_kite bit 8, H1: while a partner is trained the band is 36 yd (heals reach 40) - the shaman walked after
        // a priest kiting past 28 yd instead of healing him
        else if (partner && (Dist(bot, partner) > ((uint32(Pm(c, PRM_CORE_PILLAR_KITE)) & 8u) && PkTrainedPartner(c) ? 36.0f : 28.0f) ||
                             !Los(bot, partner)))
            SetState(c, St::Reposition);
        else
            SetState(c, St::Heal);

        // emergencies (instant, usable while moving) -------------------------------------------------------
        if (sp.Emergency && sp.Emergency(c, low, onMe, partner))
            return;
        // ctl.mode bit 2 (Control.h): an instant peel for a pressed teammate (Psychic Scream, Hammer of Justice ...) before the heals
        if (CtlHealerPeel(c))
            return;
        // core.anti_restealth (AntiRestealth.h): team healthy, a rogue runs or is feared: DoT it
        if (lh >= 70.0f && !onMe && AntiRestealth(c))
            return;

        // v141: 2v1 on a lone healer - stun it while our partner hits it (no heals, free damage), and damage it ahead
        // of the top-up heals while the team is above 60% (the spec's damage gates assume an enemy DPS alive)
        if (lastT && lh >= 60.0f && !onMe)
        {
            if (k.stun && partner && partner != bot && partner->GetVictim() == lastT && Dist(partner, lastT) < 8.0f &&
                Dist(bot, lastT) < 10.0f && !Controlled(lastT) && !DamageImmune(lastT) &&
                BtPvp::DrAllows(lastT, Rank(c, k.stun)) && Cast(c, lastT, k.stun, "stun the last healer"))
                return;
            if (sp.Damage && Dist(bot, lastT) < 30.0f && Los(bot, lastT) && sp.Damage(c, lastT, 100.0f, !MovingNow(bot)))
                return;
        }

        // movement by state ----------------------------------------------------------------------------
        uint32 breakId = k.immunityBreak ? Rank(c, k.immunityBreak) : 0;
        bool wantStill = false;
        // shaman.resto2 bit 8 (Arena R2): a Restoration shaman heals with casts. Warrior + Restoration vs warrior + Disc
        // (32 matches): 18.9 "keep distance", 12.8 "peek", 11.5 "kite pillar to pillar" and 8.6 "kite slowed melee" moves
        // per 90 s match - every one of them a Lesser Healing Wave not cast. While somebody is below 80% it stands and
        // casts: no distance / peek / pillar walk, and under a melee it cannot outrun no pillar kite.
        bool const shamStill = bot->getClass() == CLASS_SHAMAN && !bot->duel && c.enemies.size() >= 2 && lh < 80.0f &&
                               (uint32(Pm(c, PRM_SHAMAN_RESTO2)) & 8u) != 0;
        bool const shamShear = bot->getClass() == CLASS_SHAMAN && !bot->duel && c.enemies.size() >= 2 && !lastT &&
                               (uint32(Pm(c, PRM_SHAMAN_RESTO2)) & 128u) != 0;
        // shaman.resto3 bit 64 (RSHAM R2): an arena enemy alive but not in sight (a rogue in stealth): no walk toward the
        // enemy (offense peek into sight, Wind Shear step). Rogue + Restoration vs rogue + Disc, 16 matches: the shaman
        // walked to 8-11 yd of the stealthed rogue in the first 6 s and ate the Cheap Shot in 13 of 16 (old AI: 1 of 16).
        bool const shamHold = bot->getClass() == CLASS_SHAMAN && (uint32(Pm(c, PRM_SHAMAN_RESTO3)) & 64u) && c.bg &&
                              c.bg->isArena() &&
                              c.bg->GetAlivePlayersCountByTeam(bot->GetBgTeamId() == TEAM_ALLIANCE ? TEAM_HORDE : TEAM_ALLIANCE) >
                                  c.enemies.size();
        // shaman.resto3 bit 128 (RSHAM R3): our partner Sapped while an enemy is unseen - the rogue stands next to it and
        // opens on us next (19 of 32 brain matches vs rogue + Disc: Sap on our rogue at ~5 s, Cheap Shot on the shaman
        // 1.3-1.8 s later at 6-10 yd, the shaman still walking "to partner"). Back off from the partner to 36 yd and hold there
        // (its Sap ends with the first damage, our heals still reach it); the emergency hook drops the shield / Earthbind.
        bool shamSapRun = false;
        if (shamHold && !onMe && (uint32(Pm(c, PRM_SHAMAN_RESTO3)) & 128u) && !Rooted(bot))
            for (Player* a : c.allies)
                if (a != bot && a->IsAlive() && ai::pvp::IsSapped(a))
                {
                    float x, y, z;
                    // (far enough: hold there - the "to partner" state would walk us back in)
                    if (Dist(bot, a) >= 36.0f)
                    {
                        if (s.moving && MovingNow(bot))
                            StopMove(c);
                        shamSapRun = true;
                    }
                    else if (AwayPoint(c, a, 10.0f, nullptr, x, y, z))
                    {
                        MoveTo(c, x, y, z, "back off (partner sapped)");
                        shamSapRun = true;
                    }
                    break;
                }
        if (!shamSapRun)
        switch (s.st)
        {
            case St::SelfSurvive:
            {
                // trained: pillar to pillar - keep LOS to the partner (his peels), drag the melee out of its healer's
                // LOS, gain distance when it is slowed; run to the partner when he is far
                float d = Dist(bot, onMe);
                float x, y, z;
                // healer.stand_heal (Disc R3): a melee in contact that cannot be outrun (we are snared - Crippling Poison,
                // Hamstring, Chains of Ice - or it is not slowed) and we are hurt: no pillar walk, stand and cast. Replay
                // parena_20261119_154937: the Disc "kited pillar to pillar" at 30% speed with the rogue on it at 5% HP.
                // Kiting stays for a melee that is slowed while we are not, that is 6+ yd away, or while we are healthy.
                // shaman.resto4 bit 128 (RSHAM R4): a Restoration shaman under a melee in an arena stands and heals below
                // 90%, slowed melee or not. Ret + Resto vs Unholy DK + Disc (8 matches, the shaman died first in 7): 40-50%
                // of the trained time went to "kite pillar to pillar" / "kite slowed melee" against a DK with a ghoul,
                // Death Grip and Chains of Ice, its Healing Waves cut by the walk; the instants (Riptide, Earth Shield,
                // Stoneclaw, Earthbind) do not need the run.
                bool const shamStand = bot->getClass() == CLASS_SHAMAN && !bot->duel && c.bg && c.bg->isArena() &&
                                       (uint32(Pm(c, PRM_SHAMAN_RESTO4)) & 128u) && Hp(bot) < 90.0f && d < 8.0f;
                if (shamStand ||
                    (((Pm(c, PRM_HEALER_STAND_HEAL) > 0.5f && Hp(bot) < Pm(c, PRM_HEALER_STAND_HP) && d < 6.0f) || (shamStill && d < 8.0f)) &&
                     (Slowed(bot) || !Slowed(onMe))))
                {
                    wantStill = true;
                    if (s.moving && MovingNow(bot))
                    {
                        StopMove(c);
                        Act(c, "stand and heal (melee cannot be outrun)");
                    }
                }
                else if (partner && (Dist(bot, partner) > 18.0f || !Los(bot, partner)))
                {
                    if (AwayPoint(c, onMe, 7.0f, partner, x, y, z))
                        MoveTo(c, x, y, z, "kite to partner");
                }
                else
                {
                    // v114: pillar play only where there are pillars (arena / battleground); in a duel / open world an
                    // unslowed melee in contact cannot be outrun: stand and cast (matrix: the Disc "kited pillar to pillar"
                    // on open ground with the warrior on top of it, 0 Flash Heals, 15k healing per duel)
                    if (!c.world && (!s.losValid || c.now - s.losPickMs > 1200))
                    {
                        s.losValid = PillarSpot(c, partner, onMe, 3.0f, s.lx, s.ly, s.lz);
                        s.losPickMs = c.now;
                    }
                    if (!c.world && s.losValid && bot->GetDistance2d(s.lx, s.ly) > 1.5f)
                        MoveTo(c, s.lx, s.ly, s.lz, "kite pillar to pillar");
                    // v124: outside arenas (no pillars) kite a slowed melee only when low or while it bursts; otherwise
                    // stand and cast (Resto shaman vs warrior: 132 "kite slowed melee" per duel instead of casting)
                    else if (!Controlled(onMe) && (Slowed(onMe) || d > 4.0f) &&
                             (Hp(bot) < Pm(c, c.world ? PRM_HEALER_KITE_HP_WORLD : PRM_HEALER_KITE_HP_DUEL) || EnemyBursting(onMe)) && AwayPoint(c, onMe, 8.0f, partner, x, y, z))
                        MoveTo(c, x, y, z, "kite slowed melee");
                    else
                    {
                        wantStill = true;
                        if (s.moving && MovingNow(bot))
                            StopMove(c);
                    }
                }
                break;
            }
            case St::LosBreak:
            {
                if (!s.losValid || c.now - s.losPickMs > 1500)
                {
                    s.losValid = LosBreakPoint(c, casterOnMe, partner, s.lx, s.ly, s.lz);
                    s.losPickMs = c.now;
                }
                if (s.losValid)
                    MoveTo(c, s.lx, s.ly, s.lz, "los break (pillar)");
                else
                {
                    // v118: no LOS object in reach (duel field, open world): stand and cast - before, the priest stood
                    // in "LosBreak" without moving and without its cast-time heals (Disc vs Frost mage)
                    wantStill = true;
                    if (s.moving && MovingNow(bot))
                        StopMove(c);
                }
                break;
            }
            case St::Reposition:
            {
                if (partner)
                    MoveTo(c, partner->GetPositionX(), partner->GetPositionY(), partner->GetPositionZ(), "to partner");
                break;
            }
            default:
            {
                // walk into immunity-break range of a bubbled enemy
                Player* bubbled = nullptr;
                for (Player* e : c.enemies)
                    if ((e->HasAura(A_DIVINE_SHIELD) || e->HasAura(A_ICE_BLOCK)) && (Dist(bot, e) >= 27.0f || !Los(bot, e)))
                        bubbled = e;
                if (bubbled && breakId && lh > 45.0f && !OnCd(bot, breakId))
                {
                    MoveTo(c, bubbled->GetPositionX(), bubbled->GetPositionY(), bubbled->GetPositionZ(), "to mass dispel range");
                    break;
                }
                // shaman.resto2 bit 128 (Arena R2): Wind Shear reaches 25 yd. The old AI walks into its reach ("reach spell")
                // and landed 10.7 Wind Shears per match on the enemy Disc (its Flash Heals 5.7 per match instead of 7.9); the
                // brain stood where the fight was, 30+ yd from that healer or behind a pillar: 2.4. Nobody below 50% and Wind
                // Shear (nearly) ready: step to a spot 20 yd from the enemy healer, in its sight, on our partner's side, still
                // within 30 yd and sight of the partner.
                if (shamShear && !shamHold && lh >= 70.0f)
                {
                    Player* eh = nullptr;
                    for (Player* e : c.enemies)
                        if (IsHealerP(e) && !Controlled(e) && !InBreakableCc(e) && !DamageImmune(e))
                            eh = e;
                    uint32 const ws = Rank(c, 57994);
                    if (eh && ws && bot->GetSpellCooldownDelay(ws) < 2000 && (Dist(bot, eh) > 23.0f || !Los(bot, eh)))
                    {
                        Unit* ref = partner && partner != bot ? static_cast<Unit*>(partner) : static_cast<Unit*>(bot);
                        float base = std::atan2(ref->GetPositionY() - eh->GetPositionY(), ref->GetPositionX() - eh->GetPositionX());
                        // (R2i: the spot stays within 22 yd of the partner - at 30 the "to partner" state pulled us back: 11.5
                        // "move to partner" per match - and the walk is at most 18 yd)
                        float bx = 0.0f, by = 0.0f, bz = 0.0f, bestWalk = 18.0f;
                        for (float off : {0.0f, 0.4f, -0.4f, 0.8f, -0.8f, 1.2f, -1.2f})
                        {
                            float px = eh->GetPositionX() + 20.0f * std::cos(base + off);
                            float py = eh->GetPositionY() + 20.0f * std::sin(base + off);
                            float pz = bot->GetPositionZ();
                            float walk = bot->GetDistance2d(px, py);
                            if (walk >= bestWalk || !PointOk(bot, px, py, pz) || !LosFromPoint(eh, px, py, pz))
                                continue;
                            if (partner && partner != bot && (partner->GetDistance2d(px, py) > 22.0f || !LosFromPoint(partner, px, py, pz)))
                                continue;
                            bestWalk = walk;
                            bx = px;
                            by = py;
                            bz = pz;
                        }
                        if (bestWalk < 18.0f && bestWalk > 1.5f)
                        {
                            MoveTo(c, bx, by, bz, "step to wind shear range");
                            break;
                        }
                    }
                }
                if (shamStill || shamShear)
                {
                    // (bit 128: no pillar hiding from the enemy healer either - we want it in sight)
                    wantStill = true;
                    if (s.moving && MovingNow(bot))
                        StopMove(c);
                    break;
                }
                // keep away from enemy melee that is not on us; otherwise stand still and cast
                Player* closeMelee = MeleeOn(c, bot, 12.0f);
                // core.pillar_kite bit 8, H2 (PILLAR_KITE_DESIGN.md 3, Fable 2026-11-29: 74% of the "keep distance" / pillar moves in
                // a partner's death window had no melee within 8 yd of us): while a partner is trained, only a melee that has US
                // as its victim within 8 yd moves us
                if (closeMelee && (uint32(Pm(c, PRM_CORE_PILLAR_KITE)) & 8u) && PkTrainedPartner(c) &&
                    (closeMelee->GetVictim() != bot || Dist(bot, closeMelee) > 8.0f))
                    closeMelee = nullptr;
                float x, y, z;
                // v141: the last enemy is a healer - into its range and LOS (Holy Shock 20 yd), no pillar hiding from it
                if (lastT && (Dist(bot, lastT) > 18.0f || !Los(bot, lastT)))
                {
                    MoveTo(c, lastT->GetPositionX(), lastT->GetPositionY(), lastT->GetPositionZ(), "close in on the last healer");
                    break;
                }
                // healer.duel_close (R3): 1v1 against a non-melee that stands beyond our spells (a hunter shoots from 35-41
                // yd, Discipline reaches 30): walk in to 26 yd while we are above 50% - the healer layer only ever closed in
                // on a healer and would stand still under fire for the whole duel
                if (Pm(c, PRM_HEALER_DUEL_CLOSE) > 0.5f && c.enemies.size() == 1 && (!partner || partner == bot) && !closeMelee &&
                    lh >= 50.0f && !Rooted(bot))
                {
                    Player* e = c.enemies[0];
                    if (!IsMeleeP(e) && !InBreakableCc(e) && !DamageImmune(e) && (Dist(bot, e) > 26.0f || !Los(bot, e)))
                    {
                        MoveTo(c, e->GetPositionX(), e->GetPositionY(), e->GetPositionZ(), "close in (out of range)");
                        break;
                    }
                }
                // v142: arena, team healthy, mana to spend: be where the damage target can be hit - next to the partner
                // when it sees the target, else toward the target - and stand there instead of behind the pillar.
                // Mage + Disc mirror: the Disc was idle 39.5% of engaged time, 10-15 s without a cast at 50-90% mana
                // after each "reposition (pillar)" (no enemy in LOS), 7 of 16 matches timed out.
                // (shaman.resto3 bit 64: with an enemy unseen, trail the partner at 18 yd - the old AI follows at ~20 and
                // its rogue opens first; the brain stopped at 28 yd, team.leash held our rogue back and the enemy rogue
                // reached the shaman first)
                if (shamHold && partner && partner != bot && !closeMelee &&
                    (Dist(bot, partner) > 18.0f || !Los(bot, partner)))
                {
                    MoveTo(c, partner->GetPositionX(), partner->GetPositionY(), partner->GetPositionZ(),
                           "trail partner (unseen enemy)");
                    break;
                }
                Player* pk = DamageTarget(c);
                float myMana = 100.0f * bot->GetPower(POWER_MANA) / std::max<uint32>(1, bot->GetMaxPower(POWER_MANA));
                // (shaman.resto_mana_floor, RSHAM R3: no walk to a damage spot the floor will not let us cast from)
                float const offMana = bot->getClass() == CLASS_SHAMAN ? std::max(30.0f, Pm(c, PRM_SHAMAN_RESTO_MANA_FLOOR)) : 30.0f;
                bool offense = !c.world && !lastT && pk && lh >= 80.0f && myMana > offMana && !closeMelee && !DiscPressHold(c);
                if (offense && (Dist(bot, pk) > 30.0f || !Los(bot, pk)))
                {
                    if (partner && partner != bot && Los(partner, pk) && Dist(partner, pk) < 30.0f && Dist(bot, partner) > 3.0f)
                        MoveTo(c, partner->GetPositionX(), partner->GetPositionY(), partner->GetPositionZ(), "peek (to partner)");
                    else if (!shamHold)
                        MoveTo(c, pk->GetPositionX(), pk->GetPositionY(), pk->GetPositionZ(), "peek (into los)");
                    break;
                }
                // disc.burn_step (arena R1b): Mana Burn reaches 30 yd and the two healers of a 2v2 stand 30-45 yd apart
                // (warrior + Disc mirror 2026-11-20/21: 100% of the samples before the first death, rogue mirror 66%), so
                // disc.mana_eco bit 32 fired 0.09 times per match. Team safe, mana to spend, the enemy healer has mana and
                // is in sight: step onto the line to it, 26 yd out, when that spot is clear of enemy melee (13 yd) and
                // still in reach of the partner. Retail 3.3.5: Mana Burn takes 10% of the target's mana per 3 s cast.
                if (offense && bot->getClass() == CLASS_PRIEST && Pm(c, PRM_DISC_BURN_STEP) > 0.5f && (uint32(Pm(c, PRM_DISC_MANA_ECO)) & 32u) &&
                    c.allies.size() > 1 && c.enemies.size() > 1 && myMana > Pm(c, PRM_DISC_BURN_MIN_MANA) && !(pk && Hp(pk) < 50.0f))
                {
                    Player* eh = nullptr;
                    for (Player* e : c.enemies)
                        if (IsHealerP(e) && e->getPowerType() == POWER_MANA && e->GetMaxPower(POWER_MANA) &&
                            e->GetPower(POWER_MANA) * 100 >= e->GetMaxPower(POWER_MANA) * 12 && !InBreakableCc(e) && !DamageImmune(e))
                            eh = e;
                    // (R1c: the range test is the cast's own - Dist - and the spot is searched on a 25 yd circle around the
                    // healer, nearest walk first: clear of enemy melee by 10 yd, in sight of the healer and of our partner.
                    // R1b took only the point on the straight line; with the melee fight on that line the priest stopped
                    // 30.4 yd out - side B of the smoke run: 0 Mana Burns in 8 matches, side A 2.5 per match.)
                    if (eh && Dist(bot, eh) > 28.5f && bot->GetDistance2d(eh) < 50.0f)
                    {
                        float base = std::atan2(bot->GetPositionY() - eh->GetPositionY(), bot->GetPositionX() - eh->GetPositionX());
                        float bx = 0.0f, by = 0.0f, bz = 0.0f, bestWalk = 24.0f;
                        for (float off : {0.0f, 0.35f, -0.35f, 0.7f, -0.7f, 1.05f, -1.05f, 1.4f, -1.4f})
                        {
                            float px = eh->GetPositionX() + 25.0f * std::cos(base + off);
                            float py = eh->GetPositionY() + 25.0f * std::sin(base + off);
                            float pz = bot->GetPositionZ();
                            float walk = bot->GetDistance2d(px, py);
                            if (walk >= bestWalk || !PointOk(bot, px, py, pz) || !LosFromPoint(eh, px, py, pz))
                                continue;
                            if (partner && partner != bot && (partner->GetDistance2d(px, py) > 34.0f || !LosFromPoint(partner, px, py, pz)))
                                continue;
                            bool clear = true;
                            for (Player* e : c.enemies)
                                if (IsMeleeP(e) && !Controlled(e) && e->GetDistance2d(px, py) < 10.0f)
                                    clear = false;
                            if (!clear)
                                continue;
                            bestWalk = walk;
                            bx = px;
                            by = py;
                            bz = pz;
                        }
                        if (bestWalk < 24.0f)
                        {
                            MoveTo(c, bx, by, bz, "step to mana burn range");
                            break;
                        }
                    }
                }
                // proactive pillar play while the team is safe: a spot with LOS to the partner and out of the enemy
                // casters' / healer's LOS (re-evaluated every 2 s, moved to only when clearly better)
                if (!offense && !lastT && lh > 60.0f && !closeMelee && (!s.losValid || c.now - s.losPickMs > 2000))
                {
                    s.losValid = PillarSpot(c, partner, nullptr, 6.0f, s.lx, s.ly, s.lz);
                    s.losPickMs = c.now;
                }
                if (!offense && !lastT && lh > 60.0f && !closeMelee && s.losValid && bot->GetDistance2d(s.lx, s.ly) > 1.5f)
                    MoveTo(c, s.lx, s.ly, s.lz, "reposition (pillar)");
                // priest peel package (owner feedback 2026-11-14: "Psychic Scream, then run out of melee range"): while our
                // fear holds the melee (> 2.5 s left), open the gap - the melee then has to cross it again under our casts
                else if (Player* fm = FearedMeleeNear(c, 18.0f); fm && bot->getClass() == CLASS_PRIEST && AwayPoint(c, fm, 10.0f, partner, x, y, z))
                    MoveTo(c, x, y, z, "run from feared melee");
                else if (closeMelee && !Controlled(closeMelee) && Slowed(closeMelee) && AwayPoint(c, closeMelee, 6.0f, partner, x, y, z))
                    MoveTo(c, x, y, z, "keep distance");
                else
                {
                    wantStill = true;
                    if (s.moving && MovingNow(bot))
                        StopMove(c);
                }
                break;
            }
        }

        // heals ------------------------------------------------------------------------------------------
        if (sp.Heal && sp.Heal(c, low, onMe, partner, wantStill))
            return;
        if (TeamTick(c, *sp.kit))
            return;
        // ctl.r3 bit 2 (Control.h): the enemy healer sits in a hard CC and our team is safe - our damage goes on the kill
        // target now (the spec's own mana gates still apply; 10% mana is kept)
        if (Player* go = CtlGoTarget(c))
            if (100.0f * bot->GetPower(POWER_MANA) / std::max<uint32>(1, bot->GetMaxPower(POWER_MANA)) > 10.0f && sp.Damage &&
                sp.Damage(c, go, lh, wantStill))
                return;

        // Immunity break (Mass Dispel a Divine Shield / Ice Block) when we are not about to be interrupted
        if (breakId && lh > 45.0f && CastSafe(c, 1700))
            for (Player* e : c.enemies)
                if (e->HasAura(A_DIVINE_SHIELD) || e->HasAura(A_ICE_BLOCK))
                {
                    if (Dist(bot, e) < 28.0f && Los(bot, e))
                    {
                        if (CastAt(c, e, k.immunityBreak, "mass dispel immunity"))
                            return;
                    }
                    else if (!onMe && !OnCd(bot, breakId))
                    {
                        MoveTo(c, e->GetPositionX(), e->GetPositionY(), e->GetPositionZ(), "to mass dispel range");
                        return;
                    }
                }

        // utility when healthy -------------------------------------------------------------------------------
        Player* dt = DamageTarget(c);
        if (sp.Utility && sp.Utility(c, low, partner, dt))
            return;

        // Damage when the team is safe (owner): nobody below 60%, no melee on us, mana to spare. Healing above
        // always came first.
        float mana = 100.0f * bot->GetPower(POWER_MANA) / std::max<uint32>(1, bot->GetMaxPower(POWER_MANA));
        // v118: the last enemy below 35% is worth the mana too (Disc vs Frost mage: the mage sat at 12% for 200 s while
        // the priest kept its last 30% of mana for heals it could no longer afford)
        bool finish = dt && c.enemies.size() == 1 && Hp(dt) < Pm(c, PRM_HEALER_FINISH_HP);
        // v129: 1v1 against a healer: damage is what ends it (bench dampening), spend the mana on it down to 8%
        bool healerDuel = (c.enemies.size() == 1 && IsHealerP(c.enemies[0]) &&
                           !(Pm(c, PRM_HEALER_DUEL_FIX) > 0.5f && EnemyUnseen(c))) || lastT;
        // TB_MANA (64, Team.h): in an arena team fight damage spells only above 60% mana (both healers of a 2v2 mirror are at 0%
        // by 60-80 s: the priest's free-cast time went into Smite / Holy Fire / Mind Blast, and casting stops the spirit regen)
        float dmgMana = (!c.world && !healerDuel && !finish && (TeamBits(c) & 64u)) ? 60.0f : Pm(c, PRM_HEALER_DMG_MANA);
        bool safe = lh >= (healerDuel ? 50.0f : Pm(c, PRM_HEALER_DMG_SAFE_HP)) && !MeleeOn(c, bot, 8.0f) && (mana > dmgMana || finish || (healerDuel && mana > 8.0f));
        if (safe && sp.Damage && sp.Damage(c, dt, lh, wantStill))
            return;
        // v118: nothing else to do: wand the damage target (out of mana, or mana kept for heals) - no idle GCDs
        if (dt && wantStill && lh >= 50.0f && !InBreakableCc(dt) && !DamageImmune(dt) && !DiscPressHold(c))
            WandShot(c, dt);
        else if (DiscPressHold(c) && bot->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL))
            bot->InterruptSpell(CURRENT_AUTOREPEAT_SPELL);  // disc.press bit 1: a running wand stops too
    }
}  // namespace BrainImpl
