/*
 * mod-bot-tactics - PvP brain: Feral control play in arenas (feral.ctl, FERAL_CTL_R1.md; included after Control.h).
 *
 * Owner 2026-11-26: "Feral druids sometimes have an instant Cyclone. Why don't they use it on my healer?" His live
 * replays (16 matches vs a bot Feral): 5.6 Predator's Swiftness procs per match, 2.5 used (1.2 Healing Touch, 0.75
 * Cyclone, 0.6 Entangling Roots), 1.4 expired; his healer Cycloned 0.44 times per match, only when the kill target was
 * already below melee.killwindow_hp. Maim went out 3.9 times per match, 2 of 63 with his healer in a CC.
 * Retail 3.3.5 Feral in arena: the proc is the Feral's CC - an instant Cyclone on the enemy healer as the kill window
 * opens (target low / stunned / burst up), or on the DPS that peels; Maim the kill target while the healer sits in it;
 * Bear Form for Feral Charge (Bear) / Bash on a heal. Predator's Swiftness: finishers have a 20% chance per combo point
 * to make the next Nature spell with a base cast time under 10 s instant (wowhead.com/wotlk/spell=69369).
 *
 * feral.ctl bits (arena with a partner only; default 0):
 *   1  proc Cyclone on the enemy healer in the kill window: our target below feral.ctl_hp, or below it + 10 with a stun
 *      on it (not our Cyclone), our / a teammate's burst running, or Maim ready to follow (bit 8); at full Cyclone DR, the healer not in a CC already, not claimed by a
 *      teammate's CC, not hit by a teammate. Ahead of the swiftness Healing Touch unless we are below 35%.
 *   2  keep the proc for the CC: no swiftness Entangling Roots while an enemy healer is up and the proc has > 2.5 s
 *      left; a proc about to expire (< 2 s) goes on the healer with the target below feral.ctl_hp, else a Healing Touch
 *      below 85%.
 *   4  proc Cyclone on the peeler: an enemy damage dealer (not our target) on us while we press our target (below 80%
 *      or the enemy healer), or on our healer below feral.ctl_peel_hp. Same DR / CC / claim rules.
 *   8  Maim the kill target while the enemy healer sits in a hard CC with >= 2 s left (3+ points, 2+ below 40%), full DR.
 *   16 Bear Form for the interrupt: the enemy healer casts / channels a heal 8-25 yd away while our target is below feral.ctl_hp + 25:
 *      Dire Bear Form, Feral Charge (Bear) (interrupt + 4 s immobilize), Bash if it is in reach and free, Cat Form.
 *      A heal in melee reach (no combo points on the healer for a Maim): Bear Form + Bash. Needs the rage from Furor.
 *   32 hold the plain stun Maim (4+ points) while the enemy healer is free and can reach the target; the interrupt Maim,
 *      the kill window and bit 8 still Maim.
 */

#ifndef MOD_BOT_TACTICS_BRAIN_FERALCTL_H
#define MOD_BOT_TACTICS_BRAIN_FERALCTL_H

namespace BrainImpl
{
    enum : uint32
    {
        FC_PROC_HEALER = 1,
        FC_PROC_KEEP = 2,
        FC_PROC_PEELER = 4,
        FC_MAIM_WINDOW = 8,
        FC_BEAR = 16,
        FC_MAIM_HOLD = 32
    };
    enum : uint32
    {
        FCS_BEAR = 5487, FCS_DIREBEAR = 9634, FCS_BEAR_CHARGE = 16979, FCS_BASH = 5211
    };

    uint32 FeralCtlBits(Ctx& c)
    {
        if (c.bot->getClass() != CLASS_DRUID || c.s->tab != 1 || !CtlArena(c))
            return 0;
        return uint32(Pm(c, PRM_FERAL_CTL));
    }

    // the Bear Form plan of bit 16
    struct FeralBearPlan
    {
        uint32 until = 0;
        uint64 healer = 0;
        bool charged = false;
    };
    std::mutex g_fcLock;
    std::unordered_map<uint64, FeralBearPlan> g_fcBear;

    int32 FeralProcLeft(Player* bot)
    {
        Aura* a = bot->GetAura(FD_PREDSWIFT);
        return a ? a->GetDuration() : 0;
    }

    // a teammate (not us) deals damage to e right now: no Cyclone onto it (immune, the damage is lost)
    bool FeralTeamOn(Ctx& c, Player* e)
    {
        for (Player* a : c.allies)
            if (a != c.bot && !IsHealerP(a) && (a->GetVictim() == e || a->GetTarget() == e->GetGUID()))
                return true;
        return false;
    }

    // the instant (Predator's Swiftness) Cyclone through the control layer's rules: full DR, no overlap with a CC on it,
    // no teammate's CC claimed on it, not immune, the claim / no-damage window for the team afterwards
    bool FeralProcCyclone(Ctx& c, Player* e, Player* kill, char const* why)
    {
        Player* bot = c.bot;
        if (!e || !bot->HasAura(FD_PREDSWIFT) || !InCat(bot) || InBreakableCc(e) || e->HasAura(FD_CYCLONE) ||
            FeralTeamOn(c, e))
            return false;
        static CtlSpell const cyc = {FD_CYCLONE, uint16(CF_OFF | CF_SWIFT | CF_IMMUNE), 0.0f};
        return CtlTry(c, e, cyc, kill, false, why, true, -1.0f) == 1;
    }

    // Maim can follow the Cyclone now (bit 8): ready, full DR, 3+ points on t
    bool FeralMaimNext(Ctx& c, Player* t)
    {
        uint32 maim = Rank(c, FD_MAIM);
        return (FeralCtlBits(c) & FC_MAIM_WINDOW) && maim && !OnCd(c.bot, maim) && CtlDrFull(t, maim) &&
               c.bot->GetComboPoints(t) >= 3 && !Controlled(t) && !PhysImmune(t);
    }

    // Our kill target is in a kill window. Low (below hpLine); or below hpLine + 10 with a stun on it (not our Cyclone),
    // a burst of ours running, or our Maim ready to follow (Cyclone the healer, then Maim). fc1 (stunned at any health)
    // Cycloned the healer with the target at >= 60% in 19 of 21 casts: 1 kill, 2-4 vs 5-2 for the base.
    // fc2 (+ 20): 15 of 21 still at 60-80%, 2 kills, 3-5 vs 5-3 (Control.h: a healer CC at >= 60% converts ~never).
    char const* FeralKillWindow(Ctx& c, Player* t, float hpLine)
    {
        if (!t || DamageImmune(t) || TeamBigDefensive(c.bot, t))
            return nullptr;
        if (Hp(t) < hpLine)
            return "healer, kill target low";
        if (Hp(t) >= hpLine + 10.0f)
            return nullptr;
        if (HardCcLeft(t) >= 1000 && !InBreakableCc(t) && !t->HasAura(FD_CYCLONE))
            return "healer, kill target stunned";
        for (Player* a : c.allies)
            if (!IsHealerP(a) && CtlBursting(a))
                return "healer, burst";
        if (FeralMaimNext(c, t))
            return "healer, maim next";
        return nullptr;
    }

    // the enemy healer can heal t: alive, not in a hard CC, in 40 yd and sight of it
    bool FeralHealerFree(Ctx& c, Player* t, Player*& h)
    {
        h = nullptr;
        for (Player* e : c.enemies)
            if (IsHealerP(e) && e != t)
                h = e;
        if (!h)
            return false;
        if (HardCcLeft(h) > 500 || InBreakableCc(h) || h->HasAura(FD_CYCLONE))
            return false;
        return Dist(h, t) <= 40.0f && Los(h, t);
    }

    // bit 32 (FeralRotation): the plain stun Maim waits for the healer CC
    bool FeralMaimHeld(Ctx& c, Player* t, bool killWindow)
    {
        if (!(FeralCtlBits(c) & FC_MAIM_HOLD) || killWindow)
            return false;
        Player* h = nullptr;
        return FeralHealerFree(c, t, h);
    }

    // bit 2 (FeralTricks): no swiftness Roots while the proc is kept for a Cyclone
    bool FeralProcKept(Ctx& c)
    {
        if (!(FeralCtlBits(c) & FC_PROC_KEEP) || FeralProcLeft(c.bot) <= 2500)
            return false;
        for (Player* e : c.enemies)
            if (IsHealerP(e))
                return true;
        return false;
    }

    // bit 16: Bear Form - Feral Charge (Bear) / Bash on the enemy healer - Cat Form. true = owns the tick.
    bool FeralBearTick(Ctx& c)
    {
        Player* bot = c.bot;
        uint64 key = bot->GetGUID().GetRawValue();
        FeralBearPlan plan;
        {
            std::lock_guard<std::mutex> lock(g_fcLock);
            auto it = g_fcBear.find(key);
            if (it == g_fcBear.end() || !it->second.until)
                return false;
            plan = it->second;
        }
        auto finish = [&]()
        {
            std::lock_guard<std::mutex> lock(g_fcLock);
            g_fcBear[key].until = 0;
            return false;  // Maintain shifts back into Cat Form
        };
        Player* h = ObjectAccessor::FindPlayer(ObjectGuid(plan.healer));
        if (c.now > plan.until || !h || !h->IsAlive() || DamageImmune(h) || Controlled(bot))
            return finish();
        ShapeshiftForm form = bot->GetShapeshiftForm();
        bool bear = form == FORM_BEAR || form == FORM_DIREBEAR;
        if (!bear)
        {
            uint32 bf = bot->HasSpell(FCS_DIREBEAR) ? FCS_DIREBEAR : FCS_BEAR;
            SpellInfo const* si = sSpellMgr->GetSpellInfo(bf);
            if (!si || !bot->HasSpell(bf))
                return finish();
            if (bot->GetGlobalCooldownMgr().HasGlobalCooldown(si))
                return true;  // wait for the GCD (cat GCD after the last ability)
            if (form != FORM_NONE)
                bot->RemoveAurasByType(SPELL_AURA_MOD_SHAPESHIFT);
            if (Cast(c, bot, bf, "fctl: bear form (healer interrupt)"))
                return true;
            return finish();
        }
        // Furor: 10 rage on the shift (Feral Charge 5, Bash 10); without it there is nothing to do in bear
        if (bot->GetPower(POWER_RAGE) < 50)
            return finish();
        float d = Dist(bot, h);
        uint32 bash = Rank(c, FCS_BASH);
        bool bashOk = bash && !bot->HasSpellCooldown(bash) && !Controlled(h) && !PhysImmune(h) && CtlDrFull(h, bash);
        if (bot->IsWithinMeleeRange(h))
        {
            if (bashOk && Cast(c, h, FCS_BASH, "fctl: bash (healer)"))
            {
                std::lock_guard<std::mutex> lock(g_fcLock);
                g_fcBear[key].until = 0;
                return true;
            }
            if (bashOk && bot->GetPower(POWER_RAGE) >= 100)
            {
                SpellInfo const* bi = sSpellMgr->GetSpellInfo(bash);
                if (bi && bot->GetGlobalCooldownMgr().HasGlobalCooldown(bi))
                    return true;  // Bash after the charge's GCD
            }
            return finish();
        }
        if (!plan.charged && d >= 8.0f && d <= 25.0f && Los(bot, h))
        {
            uint32 fc = Rank(c, FCS_BEAR_CHARGE);
            SpellInfo const* si = fc ? sSpellMgr->GetSpellInfo(fc) : nullptr;
            if (!si || bot->HasSpellCooldown(fc))
                return finish();
            if (bot->GetGlobalCooldownMgr().HasGlobalCooldown(si))
                return true;
            if (Cast(c, h, FCS_BEAR_CHARGE, "fctl: feral charge bear (healer)"))
            {
                std::lock_guard<std::mutex> lock(g_fcLock);
                g_fcBear[key].charged = true;
                g_fcBear[key].until = c.now + 1500;  // the leap, then Bash if it is free
                return true;
            }
            return finish();
        }
        if (plan.charged)
            return true;  // in the leap
        return finish();
    }

    bool FeralBearStart(Ctx& c, Player* t)
    {
        Player* bot = c.bot;
        // Furor 5/5 (17061): 10 rage on the shift, else Bear Form brings no rage for the charge / Bash. A talent is in
        // m_talents, not m_spells (Player::HasSpell is false for it - fc3 never went bear): HasTalent / its passive aura.
        if ((!bot->HasSpell(FCS_BEAR_CHARGE) && !Rank(c, FCS_BASH)) || !(bot->HasTalent(17061, bot->GetActiveSpec()) || bot->HasAura(17061)))
            return false;
        if (ManaPct(bot) < 30.0f || Rooted(bot) || Hp(bot) < 35.0f || !t || Hp(t) >= Pm(c, PRM_FERAL_CTL_HP) + 25.0f)
            return false;
        for (Player* h : c.enemies)
        {
            if (h == t || !IsHealerP(h) || DamageImmune(h) || Controlled(h) || InBreakableCc(h))
                continue;
            // a heal being cast (>= 0.7 s left) or channelled (Penance)
            Spell* sp = h->GetCurrentSpell(CURRENT_GENERIC_SPELL);
            auto friendly = [h](Spell* s)
            {
                Unit* tu = s->m_targets.GetUnitTarget();
                return s->GetSpellInfo()->IsPositive() || (tu && (tu == h || tu->IsFriendlyTo(h)));
            };
            bool heal = sp && sp->getState() != SPELL_STATE_DELAYED && friendly(sp) && sp->GetCastTimeRemaining() >= 700;
            Spell* ch = h->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
            heal = heal || (ch && friendly(ch));
            if (!heal)
                continue;
            float d = Dist(bot, h);
            uint32 fc = Rank(c, FCS_BEAR_CHARGE);
            bool charge = fc && !bot->HasSpellCooldown(fc) && d >= 8.0f && d <= 25.0f && Los(bot, h);
            uint32 bash = Rank(c, FCS_BASH);
            bool bash5 = bash && !bot->HasSpellCooldown(bash) && bot->IsWithinMeleeRange(h) && bot->GetComboPoints(h) == 0 &&
                         !PhysImmune(h) && CtlDrFull(h, bash);
            if (!charge && !bash5)
                continue;
            {
                std::lock_guard<std::mutex> lock(g_fcLock);
                FeralBearPlan& p = g_fcBear[bot->GetGUID().GetRawValue()];
                p.until = c.now + 2500;
                p.healer = h->GetGUID().GetRawValue();
                p.charged = false;
            }
            return FeralBearTick(c);
        }
        return false;
    }

    // From FeralMaintain (after Prowl, before Cat Form upkeep). true = acted / owns the tick.
    bool FeralCtl(Ctx& c, Player* t)
    {
        uint32 bits = FeralCtlBits(c);
        if (!bits || c.enemies.size() < 2)
            return false;
        Player* bot = c.bot;
        if ((bits & FC_BEAR) && FeralBearTick(c))
            return true;
        if (!InCat(bot) || Casting(bot) || !t)
            return false;
        float const hpLine = Pm(c, PRM_FERAL_CTL_HP);
        Player* h = nullptr;
        for (Player* e : c.enemies)
            if (IsHealerP(e) && e != t)
                h = e;
        bool const proc = bot->HasAura(FD_PREDSWIFT);
        int32 const procLeft = FeralProcLeft(bot);
        bool const inMelee = bot->IsWithinMeleeRange(t);
        // 1: the healer Cyclone as the kill window opens
        if (proc && (bits & FC_PROC_HEALER) && h && Hp(bot) >= 35.0f && inMelee)
            if (char const* why = FeralKillWindow(c, t, hpLine))
            {
                std::string w = std::string("fctl ") + why;
                if (FeralProcCyclone(c, h, t, w.c_str()))
                    return true;
            }
        // 4: the peeler
        if (proc && (bits & FC_PROC_PEELER) && Hp(bot) >= 35.0f)
        {
            bool pressing = Hp(t) < 80.0f || IsHealerP(t);
            for (Player* e : c.enemies)
            {
                if (e == t || IsHealerP(e) || Controlled(e) || InBreakableCc(e))
                    continue;
                bool onUs = pressing && (e->GetVictim() == bot || e->GetTarget() == bot->GetGUID()) &&
                            (IsMeleeP(e) ? Dist(e, bot) <= 6.0f : Dist(e, bot) <= 40.0f);
                Player* mate = c.healer;
                bool onMate = mate && mate != bot && Hp(mate) < Pm(c, PRM_FERAL_CTL_PEEL_HP) &&
                              (e->GetVictim() == mate || e->GetTarget() == mate->GetGUID()) &&
                              (IsMeleeP(e) ? Dist(e, mate) <= 6.0f : Dist(e, mate) <= 40.0f);
                if ((onUs || onMate) && FeralProcCyclone(c, e, t, onMate ? "fctl peeler (on our healer)" : "fctl peeler (on us)"))
                    return true;
            }
        }
        // 2: a proc about to expire is not wasted
        if (proc && (bits & FC_PROC_KEEP) && procLeft > 0 && procLeft < 2000)
        {
            if (h && Hp(t) < hpLine && Hp(bot) >= 35.0f && FeralProcCyclone(c, h, t, "fctl healer (proc expiring)"))
                return true;
            if (Hp(bot) < 85.0f && SwiftCast(c, bot, FD_HT, "fctl: healing touch (proc expiring)"))
                return true;
        }
        // 8: Maim the kill target while the healer sits in a CC
        if ((bits & FC_MAIM_WINDOW) && h && inMelee && HardCcLeft(h) >= 2000 && !Controlled(t) && !InBreakableCc(t) &&
            !PhysImmune(t) && !DamageImmune(t))
        {
            uint32 maim = Rank(c, FD_MAIM);
            uint8 cp = bot->GetComboPoints(t);
            if (maim && !OnCd(bot, maim) && CtlDrFull(t, maim) && cp >= (Hp(t) < 40.0f ? 2 : 3) &&
                Cast(c, t, FD_MAIM, "fctl: maim (healer cc'd)"))
                return true;
        }
        // 16: Bear Form for a heal interrupt
        if ((bits & FC_BEAR) && FeralBearStart(c, t))
            return true;
        return false;
    }

    // feral.def (DEF_FERAL_WARRIOR_R1.md) ------------------------------------------------------------------------------
    // Owner 2026-11-26: "druids could go to bear form and use some sort of ability that heals themselves when on low HP".
    // Retail 3.3.5 Feral survival: Dire Bear Form (armor x4.7 from leather, +25% Stamina), Enrage (20 rage at once, +10
    // over 10 s; Furor gives 10 on the shift), Frenzied Regeneration (22842: up to 10 rage per second into 0.3% max health
    // each, 10 s, 3 min), Survival Instincts (+30% max health, Cat / Bear) and Barkskin (-20%, any form); back to Cat when
    // the regeneration is over. Any fight (duel, arena); the plan lives next to the feral.ctl bit 16 bear plan.
    //   1  below feral.def_hp while an enemy is on us, Frenzied Regeneration ready: bear, Enrage, Frenzied Regeneration,
    //      Survival Instincts and Barkskin if ready; we walk to our healer when out of its reach; back to Cat once the
    //      regeneration is over and we are above feral.def_back_hp, or 14 s after the shift.
    //   2  in that bear: Bash (4 s stun) the melee on us at full DR when the rage allows (Frenzied Regeneration first).
    //   4  start the bear only with physical pressure: an enemy melee within 8 yd or a hunter on us (r1: the bear vs a
    //      Frost mage + Disc cost 15 -> 11 of 16 - armor does nothing against frost, the cat stopped its damage).
    enum : uint32
    {
        FDF_BEAR = 1, FDF_BASH = 2, FDF_PHYS = 4
    };
    enum : uint32
    {
        FDS_FRENZIED = 22842, FDS_ENRAGE = 5229
    };
    std::unordered_map<uint64, uint32> g_fdDefUntil;  // bot -> end of the low-HP bear plan (under g_fcLock)

    uint32 FeralDefBits(Ctx& c)
    {
        if (c.bot->getClass() != CLASS_DRUID || c.s->tab != 1)
            return 0;
        return uint32(Pm(c, PRM_FERAL_DEF));
    }

    bool FeralDefAttacked(Ctx& c)
    {
        Player* bot = c.bot;
        for (Player* e : c.enemies)
            if (!Controlled(e) && !InBreakableCc(e) && (e->GetVictim() == bot || e->GetTarget() == bot->GetGUID()) &&
                Dist(e, bot) < (IsMeleeP(e) ? 8.0f : 36.0f))
                return true;
        return false;
    }

    // bit 4: physical pressure on us - an enemy melee in 8 yd or a hunter targeting us
    bool FeralDefPhys(Ctx& c)
    {
        Player* bot = c.bot;
        for (Player* e : c.enemies)
            if (!Controlled(e) && !InBreakableCc(e) && (e->GetVictim() == bot || e->GetTarget() == bot->GetGUID()) &&
                ((IsMeleeP(e) && Dist(e, bot) < 8.0f) || (e->getClass() == CLASS_HUNTER && Dist(e, bot) < 41.0f)))
                return true;
        return false;
    }

    // From FeralMaintain, ahead of feral.ctl. true = owns the tick.
    bool FeralDef(Ctx& c, Player* t)
    {
        uint32 const bits = FeralDefBits(c);
        if (!(bits & FDF_BEAR))
            return false;
        Player* bot = c.bot;
        uint64 const key = bot->GetGUID().GetRawValue();
        uint32 until = 0;
        {
            std::lock_guard<std::mutex> lock(g_fcLock);
            auto it = g_fdDefUntil.find(key);
            if (it != g_fdDefUntil.end())
                until = it->second;
        }
        uint32 const fr = Rank(c, FDS_FRENZIED);
        if (!fr)
            return false;
        auto setUntil = [&](uint32 v)
        {
            std::lock_guard<std::mutex> lock(g_fcLock);
            g_fdDefUntil[key] = v;
        };
        if (!until)
        {
            // start: low, someone on us, the regeneration ready, not about to finish our target in Cat
            if (Hp(bot) >= Pm(c, PRM_FERAL_DEF_HP) || bot->HasSpellCooldown(fr) || Controlled(bot) || Casting(bot) ||
                !bot->IsInCombat() || !FeralDefAttacked(c) || ((bits & FDF_PHYS) && !FeralDefPhys(c)) || (t && Hp(t) < 15.0f && bot->IsWithinMeleeRange(t) && !DamageImmune(t)))
                return false;
            uint32 bf = bot->HasSpell(FCS_DIREBEAR) ? FCS_DIREBEAR : FCS_BEAR;
            if (!bot->HasSpell(bf))
                return false;
            until = c.now + 14000;
            setUntil(until);
            Act(c, "fdef: low - bear + frenzied regeneration");
        }
        ShapeshiftForm const form = bot->GetShapeshiftForm();
        bool const bear = form == FORM_BEAR || form == FORM_DIREBEAR;
        bool const regen = bot->HasAura(fr);
        // over: the regeneration ran out (or never went out) and we are fine again, or the plan timed out
        if (c.now > until || (bear && !regen && bot->HasSpellCooldown(fr) && (Hp(bot) >= Pm(c, PRM_FERAL_DEF_BACK_HP) || !FeralDefAttacked(c))))
        {
            setUntil(0);
            return false;  // Maintain shifts back into Cat Form
        }
        if (Controlled(bot))
            return true;
        if (!bear)
        {
            uint32 bf = bot->HasSpell(FCS_DIREBEAR) ? FCS_DIREBEAR : FCS_BEAR;
            SpellInfo const* si = sSpellMgr->GetSpellInfo(bf);
            if (!si || bot->HasSpellCooldown(fr))
            {
                setUntil(0);
                return false;
            }
            if (bot->GetGlobalCooldownMgr().HasGlobalCooldown(si) || Casting(bot))
                return true;  // wait for the cat global cooldown
            if (form != FORM_NONE)
                bot->RemoveAurasByType(SPELL_AURA_MOD_SHAPESHIFT);
            if (Cast(c, bot, bf, "fdef: dire bear form (low)"))
                return true;
            setUntil(0);  // no mana for the shift: stay as we are
            return false;
        }
        // in bear: rage first (Enrage, off the global cooldown), then the regeneration and the cooldowns
        if (!regen && bot->GetPower(POWER_RAGE) < 600)
            Cast(c, bot, FDS_ENRAGE, "fdef: enrage (rage for regen)");
        if (!regen && !bot->HasSpellCooldown(fr) && Cast(c, bot, FDS_FRENZIED, "fdef: frenzied regeneration"))
            return true;
        if (uint32 si = Rank(c, FD_SURVIVAL); si && !bot->HasAura(si) && !bot->HasSpellCooldown(si))
            Cast(c, bot, FD_SURVIVAL, "fdef: survival instincts (bear)");
        if (uint32 bk = Rank(c, FD_BARKSKIN); bk && !bot->HasAura(bk) && !bot->HasSpellCooldown(bk))
            Cast(c, bot, FD_BARKSKIN, "fdef: barkskin (bear)");
        Player* m = MeleeOn(c, bot, 5.0f);
        // 2: Bash the melee on us (after the regeneration is running; 10 rage = 3% health for a 4 s stun)
        if ((bits & FDF_BASH) && m && regen && bot->GetPower(POWER_RAGE) >= 100 && !PhysImmune(m) && !DamageImmune(m) &&
            bot->IsWithinMeleeRange(m))
        {
            uint32 bash = Rank(c, FCS_BASH);
            if (bash && !bot->HasSpellCooldown(bash) && CtlDrFull(m, bash) && Cast(c, m, FCS_BASH, "fdef: bash (melee on us)"))
                return true;
        }
        // swing at whoever is in reach (rage), walk to our healer when out of its reach
        Player* hit = m ? m : (t && bot->IsWithinMeleeRange(t) && !InBreakableCc(t) && !DamageImmune(t) ? t : nullptr);
        if (hit && (bot->GetVictim() != hit || !bot->HasUnitState(UNIT_STATE_MELEE_ATTACKING)))
        {
            bot->SetSelection(hit->GetGUID());
            bot->Attack(hit, true);
        }
        Player* h = c.healer;
        if (h && h != bot && h->IsAlive() && !Rooted(bot) && (Dist(bot, h) > 25.0f || !Los(bot, h)))
            MoveTo(c, h->GetPositionX(), h->GetPositionY(), h->GetPositionZ(), "fdef: bear to healer");
        else if (hit && !bot->HasInArc(float(M_PI) * 0.5f, hit) && !MovingNow(bot))
            bot->SetFacingToObject(hit);
        return true;
    }
}  // namespace BrainImpl

#endif
