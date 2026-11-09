/*
 * mod-bot-tactics - PvP brain: MELEE role layer (Stage 2: Arms warrior, Unholy DK, Ret paladin).
 *
 * Per tick, in this order:
 *   reflexes     interrupt any enemy heal / CC cast in reach (kit.interrupt), anti-fear before a fear lands
 *                (Berserker Rage / Lichborne vs a ready Psychic Scream in 10 yd or a fear cast on us)
 *   survival     immunity < 22%, big reduction < 40%, self heal < 45%, anti-magic vs casts on us; emergency save /
 *                physical immunity / freedom for our healer
 *   peel         enemy melee on our healer (and our healer < 65% or trained by two): short CC, snare, pull,
 *                freedom; with the healer < 45% we switch our attack onto that melee for a few seconds
 *   kill window  kill target < 45%: CC the enemy healer (Intimidating Shout / Strangulate / Repentance / Hammer of
 *                Justice; a short walk to it when it is close), burst cooldowns, immunity break on a bubble
 *   stick        gap closers (Charge / Intercept, Death Grip on a target that runs or hides), keep the target
 *                snared, freedom on ourselves, chase with pathing; a kill target out of LOS for 3 s while another
 *                enemy is close = local swap for 5 s (no blind pillar chase)
 *   rotation     spec hook
 * Stance-bound spells (warrior) switch stance first (any stance listed by the spell, battle preferred).
 */

namespace BrainImpl
{
    struct MeleeSpec
    {
        Kit const* kit;
        // rotation on the target; killWindow = target low (burst / execute)
        bool (*Rotation)(Ctx& c, Player* t, bool killWindow);
        // upkeep (stance / presence / seal / buffs / pet); true = used the GCD
        bool (*Maintain)(Ctx& c, Player* t);
        // class tricks that do not fit a kit slot (pet stun, Cleanse a teammate, Death Pact ...); true = used the GCD
        bool (*Tricks)(Ctx& c, Player* t, bool killWindow);
    };

    bool OurCcNear(Ctx& c, float r)
    {
        for (Player* e : c.enemies)
            if (Dist(c.bot, e) <= r && (InBreakableCc(e) || (c.co->ccPending == e->GetGUID() && c.now - c.co->ccPendingMs < 1500)))
                return true;
        return false;
    }

    // Warrior stances: a stance-bound spell switches to a stance it allows first (battle > berserker > defensive).
    bool StanceFor(Ctx& c, uint32 id)
    {
        if (c.bot->getClass() != CLASS_WARRIOR || !id)
            return true;
        SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
        if (!si || !si->Stances)
            return true;
        uint32 form = c.bot->GetShapeshiftForm();
        if (form && (si->Stances & (1u << (form - 1))))
            return true;
        if (c.now - c.s->lastStanceMs < 1200)
            return false;
        struct
        {
            uint32 form, spell;
        } const order[] = {{FORM_BATTLESTANCE, W_BATTLE}, {FORM_BERSERKERSTANCE, W_ZERKER}, {FORM_DEFENSIVESTANCE, W_DEFSTANCE}};
        for (auto const& o : order)
        {
            if (!(si->Stances & (1u << (o.form - 1))) || !c.bot->HasSpell(o.spell))
                continue;
            if (c.bot->CastSpell(c.bot, o.spell, false) == SPELL_CAST_OK)
            {
                c.s->lastStanceMs = c.now;
                Act(c, o.spell == W_BATTLE ? "battle stance" : (o.spell == W_ZERKER ? "berserker stance" : "defensive stance"));
                return c.bot->GetShapeshiftForm() == o.form;
            }
            return false;
        }
        return false;
    }

    // Cast with the warrior stance dance; worth a stance swap only when the spell is otherwise ready and in range.
    bool CastM(Ctx& c, Unit* t, uint32 first, char const* what)
    {
        uint32 id = Rank(c, first);
        if (!id || c.bot->HasSpellCooldown(id))
            return false;
        if (c.bot->getClass() == CLASS_WARRIOR)
        {
            SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
            if (si && si->Stances && t && t != c.bot)
            {
                float maxR = si->GetMaxRange(false, c.bot), minR = si->GetMinRange(false);
                float d = Dist(c.bot, t);
                bool inR = maxR <= 6.0f ? c.bot->IsWithinMeleeRange(t) : (d <= maxR - 0.5f && (minR <= 0.0f || d >= minR));
                if (!inR || !Los(c.bot, t))
                    return false;
            }
            if (!StanceFor(c, id))
                return false;
        }
        return Cast(c, t, first, what);
    }

    Player* EnemyHealer(Ctx& c)
    {
        for (Player* e : c.enemies)
            if (IsHealerP(e))
                return e;
        return nullptr;
    }

    // The melee's target: the coach's damage target, or a local swap (peel by pressure / unreachable kill target).
    Player* MeleeTarget(Ctx& c)
    {
        BotState& s = *c.s;
        Player* t = DamageTarget(c);
        if (s.swapTo && c.now < s.swapUntil)
        {
            Player* sw = ObjectAccessor::FindPlayer(s.swapTo);
            if (sw && std::find(c.enemies.begin(), c.enemies.end(), sw) != c.enemies.end() && !InBreakableCc(sw) &&
                !DamageImmune(sw))
                return sw;
            s.swapTo.Clear();
        }
        if (!t)
            return nullptr;
        // no blind pillar chase: kill target out of LOS for 3 s while another enemy is close and in LOS
        if (!Los(c.bot, t))
        {
            if (!s.noLosSince)
                s.noLosSince = c.now;
            if (c.now - s.noLosSince > 3000)
                for (Player* e : c.enemies)
                    if (e != t && Dist(c.bot, e) < 15.0f && Los(c.bot, e) && !InBreakableCc(e) && !DamageImmune(e))
                    {
                        s.swapTo = e->GetGUID();
                        s.swapUntil = c.now + 5000;
                        s.noLosSince = 0;
                        Act(c, "swap (kill target behind pillar)");
                        return e;
                    }
        }
        else
            s.noLosSince = 0;
        return t;
    }

    bool MeleeSurvival(Ctx& c, Kit const& k)
    {
        Player* bot = c.bot;
        float hp = Hp(bot);
        bool attacked = false;
        for (Player* e : c.enemies)
            if (!Controlled(e) && (e->GetVictim() == bot || e->GetTarget() == bot->GetGUID()) && Dist(e, bot) < 30.0f)
                attacked = true;
        if (!attacked && hp > 30.0f)
            return false;
        if (k.immune && hp < 22.0f && !bot->HasAura(R_FORBEARANCE) && Cast(c, bot, k.immune, "immunity (low)"))
            return true;
        if (k.defMajor && hp < 40.0f && Cast(c, bot, k.defMajor, "major defensive"))
            return true;
        if (k.defMinor && hp < 45.0f)
        {
            // Enraged Regeneration needs an enrage: Bloodrage / Berserker Rage first
            if (Cast(c, bot, k.defMinor, "self heal"))
                return true;
            if (bot->getClass() == CLASS_WARRIOR && !OnCd(bot, Rank(c, k.defMinor)) &&
                (Cast(c, bot, W_BLOODRAGE, "bloodrage (enrage for regen)") || Cast(c, bot, W_BERSERKER, "berserker rage (enrage for regen)")))
                return true;
        }
        // anti-magic vs a cast coming at us, or a caster on us while low
        if (k.antiMagic)
            for (Player* e : c.enemies)
            {
                if (IsMeleeP(e))
                    continue;
                Spell* sp = e->GetCurrentSpell(CURRENT_GENERIC_SPELL);
                bool castAtUs = sp && sp->m_targets.GetUnitTarget() == bot && sp->GetCastTimeRemaining() < 800;
                if ((castAtUs || (hp < 50.0f && e->GetVictim() == bot)) && Cast(c, bot, k.antiMagic, "anti-magic shell"))
                    return true;
            }
        return false;
    }

    // Anti-fear before it lands: a priest with Psychic Scream ready within 10 yd, or a fear cast at us.
    bool AntiFear(Ctx& c, Kit const& k)
    {
        if (!k.antiFear || c.now - c.s->lastAntiFearMs < 1000)
            return false;
        Player* bot = c.bot;
        uint32 id = Rank(c, k.antiFear);
        if (!id || bot->HasAura(id) || !Ready(c, id))
            return false;
        for (Player* e : c.enemies)
        {
            if (Controlled(e))
                continue;
            bool scream = e->getClass() == CLASS_PRIEST && Dist(e, bot) <= 10.0f;
            if (scream)
            {
                uint32 sc = 0;
                for (uint32 r : {10890u, 10888u, 8124u, 8122u})
                    if (e->HasSpell(r))
                    {
                        sc = r;
                        break;
                    }
                scream = sc && e->GetSpellCooldownDelay(sc) == 0;
            }
            Spell* sp = e->GetCurrentSpell(CURRENT_GENERIC_SPELL);
            bool fearCast = sp && sp->m_targets.GetUnitTarget() == bot && sp->GetSpellInfo()->HasAura(SPELL_AURA_MOD_FEAR);
            if ((scream || fearCast) && Cast(c, bot, k.antiFear, "anti-fear (pre-empt)"))
            {
                c.s->lastAntiFearMs = c.now;
                return true;
            }
        }
        return false;
    }

    // Peel for our healer: an enemy melee on it. Returns true when it used the GCD / an ability.
    bool MeleePeel(Ctx& c, Kit const& k, Player* tgt)
    {
        Player* bot = c.bot;
        BotState& s = *c.s;
        Player* healer = c.healer && c.healer != bot ? c.healer : nullptr;
        if (!healer)
            return false;
        Player* att = MeleeOn(c, healer, 6.0f);
        if (!att || PhysImmune(att))
            return false;
        int nOn = 0;
        for (Player* e : c.enemies)
            if (IsMeleeP(e) && !Controlled(e) && Dist(e, healer) <= 6.0f)
                ++nOn;
        float hh = Hp(healer);
        if (hh > 65.0f && nOn < 2)
            return false;
        SetState(c, St::PeelMate);
        if (k.allySave && hh < 18.0f && Cast(c, healer, k.allySave, "save healer"))
            return true;
        if (k.allyProtect && hh < 40.0f && !healer->HasAura(R_FORBEARANCE) && att->getClass() != CLASS_DEATH_KNIGHT &&
            Cast(c, healer, k.allyProtect, "protect healer (physical)"))
            return true;
        if (k.freedomAlly && Slowed(healer) && Cast(c, healer, k.freedomAlly, "freedom on healer"))
            return true;
        if (c.now - s.lastPeelMs > 1200)
        {
            bool fear = k.ccShort == W_INTIMIDATE;
            if (k.ccShort && att != tgt && BtPvp::DrAllows(att, Rank(c, k.ccShort)) && !(fear && FearImmune(att)) &&
                CastM(c, att, k.ccShort, "peel cc"))
            {
                s.lastPeelMs = c.now;
                return true;
            }
            if (k.slowMelee && !Slowed(att) && !att->HasAura(A_HOF) && CastM(c, att, k.slowMelee, "peel snare"))
            {
                s.lastPeelMs = c.now;
                return true;
            }
            if (k.slowRanged && !Slowed(att) && !att->HasAura(A_HOF) && CastM(c, att, k.slowRanged, "peel snare (ranged)"))
            {
                s.lastPeelMs = c.now;
                return true;
            }
            if (k.gapPull && Dist(bot, att) > 8.0f && Hp(healer) < 50.0f && CastM(c, att, k.gapPull, "peel grip"))
            {
                s.lastPeelMs = c.now;
                return true;
            }
        }
        // peel by pressure: our healer is in trouble, hit its attacker for a few seconds
        if (hh < 45.0f && att != tgt && !InBreakableCc(att) && !DamageImmune(att))
        {
            s.swapTo = att->GetGUID();
            s.swapUntil = c.now + 4000;
            Act(c, "swap onto healer's attacker");
        }
        return false;
    }

    // Kill window: CC the enemy healer (walking a few yards to it if needed). Returns true when it acted / moved.
    bool HealerCcSwap(Ctx& c, Kit const& k, Player* tgt)
    {
        Player* bot = c.bot;
        Player* eh = EnemyHealer(c);
        if (!eh || eh == tgt || Controlled(eh) || InBreakableCc(eh) || DamageImmune(eh))
            return false;
        for (uint32 cc : k.ccHealer)
        {
            if (!cc)
                continue;
            uint32 id = Rank(c, cc);
            if (!id || OnCd(bot, id) || !BtPvp::DrAllows(eh, id))
                continue;
            bool fear = cc == W_INTIMIDATE;
            if (fear && (FearImmune(eh) || Dist(eh, tgt) < 12.0f))
                continue;  // the shout would fear our kill target too (and our damage breaks it)
            if (CastM(c, eh, cc, "cc enemy healer (kill window)"))
                return true;
            SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
            float r = si ? si->GetMaxRange(false, bot) : 5.0f;
            float d = Dist(bot, eh);
            if (d > r && d - r < 12.0f && Hp(tgt) > 15.0f)
            {
                SetState(c, St::HealerCc);
                MoveTo(c, eh->GetPositionX(), eh->GetPositionY(), eh->GetPositionZ(), "to enemy healer (cc)");
                return true;
            }
        }
        return false;
    }

    void MeleeTick(Ctx& c, MeleeSpec const& sp)
    {
        Kit const& k = *sp.kit;
        Player* bot = c.bot;
        BotState& s = *c.s;
        if (bot->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
            return;
        Player* tgt = MeleeTarget(c);

        // reflexes (off-GCD first) -------------------------------------------------------------------
        if (InterruptReflex(c, k, "interrupt cast"))
            return;
        if (AntiFear(c, k))
            return;
        if (Casting(bot))
            return;

        // survival ---------------------------------------------------------------------------------
        if (MeleeSurvival(c, k))
            return;

        // peel for our healer ------------------------------------------------------------------------
        if (MeleePeel(c, k, tgt))
            return;
        tgt = MeleeTarget(c);  // a peel may have set a swap

        if (sp.Maintain && sp.Maintain(c, tgt))
            return;

        if (!tgt)
        {
            // nothing to hit (immune / in our CC): stay closest, break the immunity if we can
            PetAttack(c, nullptr);
            if (bot->GetVictim())
                bot->AttackStop();
            Player* closest = nullptr;
            for (Player* e : c.enemies)
                if (!closest || Dist(bot, e) < Dist(bot, closest))
                    closest = e;
            if (closest && k.immunityBreak && (closest->HasAura(A_DIVINE_SHIELD) || closest->HasAura(A_ICE_BLOCK)) &&
                CastM(c, closest, k.immunityBreak, "shattering throw"))
                return;
            if (closest && !InBreakableCc(closest) && (Dist(bot, closest) > 10.0f || !Los(bot, closest)))
                MoveTo(c, closest->GetPositionX(), closest->GetPositionY(), closest->GetPositionZ(), "approach");
            else if (MovingNow(bot) && s.moving)
                StopMove(c);
            SetState(c, St::Approach);
            return;
        }

        bool killWindow = Hp(tgt) < 45.0f;
        if (s.st != St::PeelMate || !MeleeOn(c, c.healer ? c.healer : bot, 6.0f))
            SetState(c, Hp(bot) < 35.0f ? St::Survive : St::Stick);

        // kill window: healer CC, burst, immunity break ---------------------------------------------------
        if (killWindow && HealerCcSwap(c, k, tgt))
            return;
        if (k.immunityBreak)
            for (Player* e : c.enemies)
                if ((e->HasAura(A_DIVINE_SHIELD) || e->HasAura(A_ICE_BLOCK)) && Dist(bot, e) < 28.0f &&
                    CastM(c, e, k.immunityBreak, "shattering throw (bubble)"))
                    return;

        float d = Dist(bot, tgt);
        bool inMelee = bot->IsWithinMeleeRange(tgt);

        // stick: gap closers, snares, freedom ------------------------------------------------------------
        if (!inMelee && c.now - s.lastGapMs > 800)
        {
            for (uint32 g : k.gapCloser)
                if (g && d > 8.0f && CastM(c, tgt, g, "gap closer"))
                {
                    s.lastGapMs = c.now;
                    return;
                }
            // Death Grip: the target runs (unslowed, not on us) or sits out of our reach
            if (k.gapPull && d > 9.0f && (!Slowed(tgt) || d > 15.0f) && !tgt->HasAura(A_DETERRENCE) &&
                Cast(c, tgt, k.gapPull, "death grip (stick)"))
            {
                s.lastGapMs = c.now;
                return;
            }
        }
        if (k.freedomSelf && Slowed(bot) && !inMelee && d > 6.0f && Cast(c, bot, k.freedomSelf, "freedom self"))
            return;
        // keep the target snared (it cannot kite us); not on a target with Hand of Freedom / in our CC
        if (!Slowed(tgt) && !tgt->HasAura(A_HOF) && !InBreakableCc(tgt))
        {
            if (k.slowMelee && inMelee && CastM(c, tgt, k.slowMelee, "snare (melee)"))
                return;
            if (k.slowRanged && (!inMelee || !IsMeleeP(tgt)) && Cast(c, tgt, k.slowRanged, "snare (ranged)"))
                return;
        }
        // AoE snare when two enemies are on us / around us
        if (k.slowAoe && !OurCcNear(c, 12.0f))
        {
            int n = 0;
            for (Player* e : c.enemies)
                if (Dist(e, bot) <= 9.0f && !Slowed(e) && !e->HasAura(A_HOF))
                    ++n;
            if (n >= 2 && CastM(c, bot, k.slowAoe, "aoe snare"))
                return;
        }

        // attack + chase -----------------------------------------------------------------------------------
        MeleeOnTarget(c, tgt);
        PetAttack(c, tgt);
        Chase(c, tgt, "stick");

        // burst in the kill window (never AoE next to our breakable CC)
        if (killWindow && inMelee && !DamageImmune(tgt))
            for (uint32 b : k.burst)
            {
                if (!b)
                    continue;
                if ((b == W_BLADESTORM) && OurCcNear(c, 10.0f))
                    continue;
                if (b == R_AVENGING && (bot->HasAura(R_FORBEARANCE) || Hp(bot) < 50.0f))
                    continue;
                if (CastM(c, b == D_GARGOYLE ? (Unit*)tgt : (Unit*)bot, b, "burst (kill window)"))
                    return;
            }

        if (sp.Tricks && sp.Tricks(c, tgt, killWindow))
            return;
        if (sp.Rotation)
            sp.Rotation(c, tgt, killWindow);
    }
}  // namespace BrainImpl
