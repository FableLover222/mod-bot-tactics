/*
 * mod-bot-tactics - PvP brain: Restoration druid = HEALER role + KIT_DRUID_RESTO + these hooks (druid helpers in
 * SpecDruidBalance.h). HoTs on the move (Rejuvenation, Lifebloom on the partner under pressure, Wild Growth),
 * Swiftmend, Nature's Swiftness + Healing Touch, Nourish / Regrowth when the cast can finish, Barkskin, self-peel
 * Cyclone / Entangling Roots / Nature's Grasp, shifting out of roots, Remove Curse / Abolish Poison priorities,
 * Innervate, Tree of Life, fake cast (Nourish started and cancelled).
 * Druid R1: key druid.resto, bits RD_* below (default 0 = this file as before).
 */

namespace BrainImpl
{
    Kit MakeRestoDruidKit()
    {
        Kit k;
        k.ccShort = B_CYCLONE;
        k.ccHealer[0] = B_CYCLONE;
        return k;
    }
    Kit const KIT_DRUID_RESTO = MakeRestoDruidKit();

    // druid.resto bits (Druid R1, FABLE_DRUID_RB_R1.md; all off by default). Evidence: the two brain 2v2 replays
    // Resto druid + Frost mage vs Assassination rogue + Disc (2026-11-20, the druid dead at 35 s / 46 s with 41% / 39%
    // mana), four vs Arcane mage + Retribution, 1250 brain duels 2026-11-15..19.
    enum : uint32
    {
        RD_POISON = 1,  // Abolish Poison: never onto its own running buff, the poison of a rogue still on the target stays, rate limit
        RD_MANA = 2,    // team fight: Lifebloom only on a hurt target, damage above druid.resto_dmg_mana, no top-up Nourish when short
        RD_SELF = 4,    // trained in a team fight: Lifebloom on ourselves too; Nature's Swiftness always gets its Healing Touch
        RD_JUKE = 8,    // the fake cast is a Starfire (Arcane) at the kicker, never a Nourish
        RD_STUN = 16    // Barkskin inside a stun / fear while attacked
    };
    uint32 RestoBits(Ctx& c) { return uint32(Pm(c, PRM_DRUID_RESTO)); }

    struct RDruPois
    {
        bool cc = false;       // a hard control (Wyvern Sting)
        bool healCut = false;  // Wound Poison, its owner away
        bool other = false;    // any other poison whose owner is away (snare, Viper Sting, damage)
    };

    RDruPois RDruPoisonScan(Unit* u)
    {
        RDruPois d;
        for (auto const& kv : u->GetAppliedAuras())
        {
            if (kv.second->IsPositive())
                continue;
            Aura const* a = kv.second->GetBase();
            SpellInfo const* si = a->GetSpellInfo();
            if (si->Dispel != DISPEL_POISON)
                continue;
            bool root = si->HasAura(SPELL_AURA_MOD_ROOT), snare = si->HasAura(SPELL_AURA_MOD_DECREASE_SPEED);
            if (si->HasAura(SPELL_AURA_MOD_STUN) || si->HasAura(SPELL_AURA_MOD_FEAR) || si->HasAura(SPELL_AURA_MOD_CONFUSE) ||
                si->HasAura(SPELL_AURA_MOD_SILENCE) || si->HasAura(SPELL_AURA_MOD_PACIFY_SILENCE) ||
                (!root && !snare && BtPvp::IsCcSpell(si)))
            {
                if (a->GetDuration() > 1500 || a->GetDuration() < 0)
                    d.cc = true;
                continue;
            }
            // its owner is still on the target: back with the next hit
            Unit* by = a->GetCaster();
            if (by && by->IsAlive() && !Controlled(by) && by->GetDistance(u) < 8.0f)
                continue;
            if (si->HasAura(SPELL_AURA_MOD_HEALING_PCT))
                d.healCut = true;
            else
                d.other = true;
        }
        return d;
    }

    // druid.resto bit 1 (replaces HealerDispel for Abolish Poison). Replays: 10 Abolish Poisons in the first 25 s of a
    // 2v2 under an Assassination rogue ("dispel self" = Crippling Poison, "dispel healing reduction" = Wound Poison, both
    // back with its next hit) against 1 Rejuvenation - the first heal on itself at 23.5 s and 32% HP in the second match;
    // 15.7 Abolish Poisons per 93 s duel vs a Subtlety rogue. Abolish Poison is a 12 s buff that takes a poison every
    // 3 s: a second cast onto a running one buys nothing.
    bool RDruPoison(Ctx& c, Player* low, Player* partner)
    {
        Player* bot = c.bot;
        uint32 ap = Rank(c, B_ABOLISHPOISON);
        if (!ap || Controlled(bot))
            return false;
        DruidMem& dm = DruidOf(c);
        Player* pt = partner && partner != bot ? partner : nullptr;
        Player* tgt = nullptr;
        char const* what = "dispel healing reduction";
        if (pt && !pt->HasAura(ap) && Hp(low) > 25.0f && RDruPoisonScan(pt).cc)
        {
            tgt = pt;
            what = "dispel partner cc";
        }
        else if (c.now - dm.poisonMs >= uint32(Pm(c, PRM_DRUID_RESTO_POISON_GAP_S) * 1000.0f))
        {
            for (Player* a : {low, pt, bot})
            {
                if (!a || a->HasAura(ap))
                    continue;
                RDruPois const d = RDruPoisonScan(a);
                bool const cut = d.healCut && Hp(a) < 80.0f;
                if (cut || (d.other && Hp(low) > 50.0f))
                {
                    tgt = a;
                    if (!cut)
                        what = "abolish poison";
                    break;
                }
            }
        }
        if (!tgt || !Cast(c, tgt, B_ABOLISHPOISON, what))
            return false;
        dm.poisonMs = c.now;
        return true;
    }

    // druid.resto bit 8: the fake cast. A Nourish started as bait is kicked in the tick it starts (the opponents of the
    // brain kick any healer cast at once) and the Nature lock takes every heal with it: 13-17 locked Nourishes per duel
    // vs death knights / an Elemental shaman, 9.9 vs a Protection warrior, 5.8 vs a Frost mage. Starfire is Arcane: a
    // kick on it costs Moonfire, and the interrupt is on cooldown for the heals that follow. Stopped after ~1 s when
    // nothing came (RDruJukeStop, called by the healer layer). Not in Tree of Life (no Arcane spell there).
    bool RDruJuke(Ctx& c, Player* low)
    {
        Player* bot = c.bot;
        BotState& s = *c.s;
        if (Hp(low) > 85.0f || Hp(low) < 35.0f || c.now - s.lastBaitMs < 6000)
            return false;
        Player* thr = InterruptThreat(c, 1600);
        if (!thr || InBreakableCc(thr) || DamageImmune(thr))
            return false;
        uint32 tree = Rank(c, B_TREE);
        if (tree && bot->HasAura(tree))
            return false;
        if (!Cast(c, thr, B_STARFIRE, "fake cast (starfire)"))
            return false;
        DruidMem& dm = DruidOf(c);
        s.lastBaitMs = c.now;
        dm.baitMs = c.now ? c.now : 1;
        dm.baitStopMs = 800 + c.now % 300;
        return true;
    }

    // druid.resto bit 8, called by the healer layer for a cast in flight that no melee kick threatens (RoleHealer.h):
    // true = it is our fake Starfire and its time is up (the layer stops it; no mana spent)
    bool RDruJukeStop(Ctx& c, Spell* cur)
    {
        Player* bot = c.bot;
        if (bot->getClass() != CLASS_DRUID || c.s->tab != 2 || !(RestoBits(c) & RD_JUKE) ||
            cur->GetSpellInfo()->Id != Rank(c, B_STARFIRE))
            return false;
        DruidMem& dm = DruidOf(c);
        if (!dm.baitStopMs || !dm.baitMs || c.now - dm.baitMs > 2500 || c.now - dm.baitMs < dm.baitStopMs)
            return false;
        dm.baitStopMs = 0;
        return true;
    }

    // druid.resto bit 16 / druid.balance bit 2, called from the Controlled branch of the brain tick (BrainImpl.h) ahead
    // of the trinket: Barkskin is usable while stunned / feared / frozen. The specs cast it only on their own tick, i.e.
    // after the stun (Resto: 17-25 s of stuns per 2v2 match vs a rogue team, Balance 20.8 s with 1.45 Barkskins).
    bool DruidCasterControlled(Ctx& c)
    {
        Player* bot = c.bot;
        if (bot->getClass() != CLASS_DRUID)
            return false;
        uint8 const tab = c.s->tab;
        if (!((tab == 2 && (RestoBits(c) & RD_STUN)) || (tab == 0 && (BalanceBits(c) & BA_STUN))))
            return false;
        if (HardCcLeft(bot) < 2000)
            return false;
        bool attacked = false;
        for (Player* e : c.enemies)
            if (!Controlled(e) && (e->GetVictim() == bot || e->GetTarget() == bot->GetGUID()) && Dist(e, bot) < 30.0f)
                attacked = true;
        uint32 bark = Rank(c, B_BARKSKIN);
        return attacked && bark && Hp(bot) < 85.0f && !bot->HasAura(bark) && Cast(c, bot, B_BARKSKIN, "barkskin (in cc)", true);
    }

    // druid.forms bit 2: the arena opens, we sit in Cat Form + Prowl: stay hidden until healing is needed (someone hurt, an
    // enemy close, us attacked) or 20 s passed; then the Tree of Life shift below breaks the stealth
    bool RestoProwlHold(Ctx& c, Player* low, Player* onMe)
    {
        Player* bot = c.bot;
        if (!(DruidForms(c) & 2u) || !c.bg || !c.bg->isArena() || !bot->HasStealthAura() || bot->IsInCombat() || onMe ||
            c.bg->GetStartTime() > 20000 || Hp(low) < 95.0f || Hp(bot) < 95.0f)
            return false;
        for (Player* e : c.enemies)
            if (Dist(bot, e) < 25.0f)
                return false;
        return true;
    }

    // druid.forms bit 4: team fight, more than one enemy left: no offense out of Tree of Life, back into it at once
    bool RestoTreeKeep(Ctx& c)
    {
        return (DruidForms(c) & 4u) && !c.bot->duel && !(c.enemies.size() <= 1 && c.hidden.empty());
    }

    bool RDruEmergency(Ctx& c, Player* low, Player* onMe, Player* partner)
    {
        Player* bot = c.bot;
        float lh = Hp(low), hp = Hp(bot);
        uint32 const bits = RestoBits(c);
        bool const team = partner && partner != bot;
        bool attacked = onMe || AttackersOf(c, bot);
        RacialSustain(c, attacked);
        if (attacked && hp < 65.0f)
            Cast(c, bot, B_BARKSKIN, "barkskin", true);
        // rooted with a melee on us: shift out (Cat Form), Tree of Life comes back in Utility
        if (Rooted(bot) && !Controlled(bot) && (onMe || attacked) && DruidShiftFree(c, "shift out of root"))
            return true;
        if (bot->GetShapeshiftForm() == FORM_CAT && c.now - DruidOf(c).shiftMs > 300 &&
            !RestoProwlHold(c, low, onMe))
        {
            uint32 tree = Rank(c, B_TREE);
            if (tree ? Cast(c, bot, B_TREE, "tree of life") : false)
                return true;
            bot->RemoveAurasByType(SPELL_AURA_MOD_SHAPESHIFT);
        }
        if (lh < 35.0f)
        {
            if (!bot->HasAura(B_NS))
                Cast(c, bot, B_NS, "nature's swiftness", true);
            if (bot->HasAura(B_NS) && Cast(c, low, B_HT, "healing touch (ns)"))
                return true;
        }
        // RD_SELF: Nature's Swiftness is up and the target went back over 35% between the two casts (a potion, a HoT tick):
        // the Healing Touch goes out anyway (replay: Nature's Swiftness at 23.5 s, its Healing Touch at 28.8 s at 21% HP)
        if ((bits & RD_SELF) && bot->HasAura(B_NS) && lh < 70.0f && Cast(c, low, B_HT, "healing touch (ns)"))
            return true;
        if (lh < 55.0f && Cast(c, low, B_SWIFTMEND, "swiftmend"))
            return true;
        // self-peel: Cyclone the melee on us when low, Nature's Grasp / Roots otherwise
        if (onMe && !Controlled(onMe) && !InBreakableCc(onMe))
        {
            if (hp < 55.0f && CastSafe(c, 1700) && BtPvp::DrAllows(onMe, Rank(c, B_CYCLONE)) && DruidCc(c, onMe, B_CYCLONE, "cyclone (self-peel)", true))
                return true;
            uint32 ng = Rank(c, B_GRASP);
            if (ng && !bot->HasAura(ng) && Cast(c, bot, B_GRASP, "nature's grasp"))
                return true;
        }
        // the partner's melee: Roots it when the partner is low (cast-time: only when it lands)
        if (partner && partner != bot)
            if (Player* onP = MeleeOn(c, partner, 6.0f))
                if (Hp(partner) < 55.0f && !Rooted(onP) && !onP->HasAura(A_HOF) && CastSafe(c, 1700) &&
                    DruidCc(c, onP, B_ROOTS, "entangling roots (peel)", true))
                    return true;
        if (HealerDispel(c, B_REMOVECURSE, DM_CURSE, low, partner))
            return true;
        if ((bits & RD_POISON) ? RDruPoison(c, low, partner) : HealerDispel(c, B_ABOLISHPOISON, DM_POISON, low, partner))
            return true;
        // HoTs (instant, usable on the move)
        uint32 rj = Rank(c, B_REJUV);
        if (lh < 95.0f && rj && !low->HasAura(rj, bot->GetGUID()) && Cast(c, low, B_REJUV, "rejuvenation"))
            return true;
        // Lifebloom on whoever a melee is on (3 stacks)
        // (a teammate only: on ourselves in a duel Lifebloom was 25 casts per round vs a Sub rogue and the mana sink of our
        // losses, 11-5; the old druid casts none and wins 12-4 with Rejuvenation, Wild Growth, Roots and Wrath / Starfire)
        Player* pressed = partner && partner != bot && MeleeOn(c, partner, 8.0f) ? partner : nullptr;
        // RD_SELF: in a team fight the trained one can be us (replays: 0 Lifeblooms on the druid under the rogue; a
        // Dispel Magic that takes a Lifebloom makes it bloom, and it shields the Rejuvenation under it)
        if ((bits & RD_SELF) && team && onMe && (!pressed || hp < Hp(pressed)))
            pressed = bot;
        if (pressed)
        {
            Aura* lb = pressed->GetAura(Rank(c, B_LIFEBLOOM), bot->GetGUID());
            // 3 stacks only while the target is hurt; a healthy one keeps 1 rolling (casters35 Resto vs Sub rogue: 35 Lifeblooms
            // per lost duel, OOM - 7-8 vs old 12-4)
            uint8 want = Hp(pressed) < 80.0f ? 3 : 1;
            // RD_MANA: none on a healthy target (28% of base mana each, 17 per match on a hunter at 94-100% HP: mana
            // 100% -> 44% in 40 s, 0% from 120 s to the end at 263 s) unless the melee on it has a burst cooldown up
            bool lbOk = true;
            if (bits & RD_MANA)
            {
                Player* m = MeleeOn(c, pressed, 8.0f);
                lbOk = Hp(pressed) < Pm(c, PRM_DRUID_RESTO_LB_HP) || (m && EnemyBursting(m));
            }
            if (lbOk && (!lb || lb->GetStackAmount() < want || (lb->GetDuration() < 1500 && Hp(pressed) < 90.0f)) &&
                Cast(c, pressed, B_LIFEBLOOM, "lifebloom"))
                return true;
        }
        int hurt = 0;
        for (Player* a : c.allies)
            if (Hp(a) < 85.0f)
                ++hurt;
        if (hurt >= 2 && Cast(c, low, B_WILDGROWTH, "wild growth"))
            return true;
        return false;
    }

    // Damage outside Tree of Life (the form casts no damage spells): in a duel / with the team healthy we leave it,
    // dot (Moonfire, Insect Swarm) and Wrath when safe; the Utility hook re-enters the tree once someone is hurt.
    bool RDruOffense(Ctx& c, Unit* t)
    {
        Player* bot = c.bot;
        // RD_MANA: in a team fight with both enemies up the mana is for heals down to druid.resto_dmg_mana (Moonfire is
        // 21% of base mana, Wrath 11%); a target below 25% is finished
        float need = 40.0f;
        if ((RestoBits(c) & RD_MANA) && c.partner && c.partner != bot && c.enemies.size() >= 2 && Hp(t) > 25.0f)
            need = Pm(c, PRM_DRUID_RESTO_DMG_MANA);
        if (100.0f * bot->GetPower(POWER_MANA) / std::max<uint32>(1, bot->GetMaxPower(POWER_MANA)) < need)
            return false;  // mana for heals first
        uint32 tree = Rank(c, B_TREE);
        if (tree && RestoTreeKeep(c))
            return false;  // druid.forms bit 4: the Utility hook puts us into the tree, no offense out of it
        if (tree && bot->HasAura(tree))
        {
            bot->RemoveAurasDueToSpell(tree);
            Act(c, "leave tree (offense)");
        }
        // a free melee: Entangling Roots first, then the casts land (the old druid: ~2 Roots per round)
        if (Player* tp = t->ToPlayer())
            if (IsMeleeP(tp) && !Rooted(tp) && !Controlled(tp) && !tp->HasAura(A_HOF) && CastSafe(c, 1700) &&
                DruidCc(c, tp, B_ROOTS, "entangling roots (offense)"))
                return true;
        uint32 mf = Rank(c, B_MOONFIRE), is = Rank(c, B_SWARM);
        if (mf && !t->HasAura(mf, bot->GetGUID()) && Cast(c, t, B_MOONFIRE, "moonfire (offense)"))
            return true;
        if (is && !t->HasAura(is, bot->GetGUID()) && Cast(c, t, B_SWARM, "insect swarm (offense)"))
            return true;
        if (CastSafe(c, 3200) && Rooted(t) && Cast(c, t, B_STARFIRE, "starfire (offense)"))
        {
            DruidOf(c).baitStopMs = 0;  // a real Starfire, not the RD_JUKE fake
            return true;
        }
        if (CastSafe(c, 2200) && Cast(c, t, B_WRATH, "wrath (offense)"))
            return true;
        return false;
    }

    bool RDruHeal(Ctx& c, Player* low, Player* onMe, Player* partner, bool wantStill)
    {
        Player* bot = c.bot;
        float lh = Hp(low);
        uint32 rg = Rank(c, B_REGROWTH);
        if (lh < 60.0f && rg && !low->HasAura(rg, bot->GetGUID()) && CastSafe(c, 2100) && Cast(c, low, B_REGROWTH, "regrowth"))
            return true;
        if (lh < 80.0f && CastSafe(c, 1600) && Cast(c, low, B_NOURISH, "nourish"))
            return true;
        uint32 const bits = RestoBits(c);
        if ((bits & RD_JUKE) ? RDruJuke(c, low) : HealerFakeCast(c, low, B_NOURISH))
            return true;
        // RD_MANA: in a team fight no top-up Nourish (target above 80%) below 60% mana - the HoTs do that
        bool const thrifty = (bits & RD_MANA) && partner && partner != bot && ManaPct(bot) < 60.0f;
        if (!thrifty && lh < (c.enemies.size() == 1 ? 80.0f : 92.0f) && wantStill && CastSafe(c, 1600) && Cast(c, low, B_NOURISH, "nourish top-up"))
            return true;
        if (onMe)
        {
            uint32 rj = Rank(c, B_REJUV);
            if (Hp(bot) < 97.0f && rj && !bot->HasAura(rj, bot->GetGUID()) && Cast(c, bot, B_REJUV, "rejuvenation self (trained)"))
                return true;
            if (Hp(bot) < (c.enemies.size() == 1 ? 65.0f : 85.0f) && Cast(c, bot, B_WILDGROWTH, "wild growth self (trained)"))
                return true;
        }
        // trained but healthy, HoTs rolling: hit back out of the tree (a healer that only tops up idles to the timeout)
        if (onMe && Hp(bot) >= (c.enemies.size() == 1 ? 68.0f : 80.0f) && lh >= (c.enemies.size() == 1 ? 68.0f : 80.0f) && !InBreakableCc(onMe) && !DamageImmune(onMe) && RDruOffense(c, onMe))
            return true;
        return false;
    }

    bool RDruUtility(Ctx& c, Player* low, Player* partner, Player* dt)
    {
        Player* bot = c.bot;
        float mana = 100.0f * bot->GetPower(POWER_MANA) / std::max<uint32>(1, bot->GetMaxPower(POWER_MANA));
        uint32 tree = Rank(c, B_TREE);
        // back into the tree once someone is hurt (outside it only for the offense, see RDruOffense)
        if (tree && !bot->HasAura(tree) && (Hp(low) < (c.enemies.size() == 1 ? 45.0f : 80.0f) || RestoTreeKeep(c)) &&
            !RestoProwlHold(c, low, nullptr) && Cast(c, bot, B_TREE, "tree of life"))
            return true;
        if (mana < 40.0f && Cast(c, bot, B_INNERVATE, "innervate self"))
            return true;
        Player* pt = partner && partner != bot ? partner : nullptr;
        uint32 th = Rank(c, B_THORNS);
        if (pt && th && IsMeleeP(pt) && !pt->HasAura(th) && Cast(c, pt, B_THORNS, "thorns partner"))
            return true;
        return false;
    }

    bool RDruDamage(Ctx& c, Player* dt, float lh, bool wantStill)
    {
        // Tree of Life casts no damage spells; outside the form a Moonfire on the kill target
        (void)wantStill;
        if (!dt || InBreakableCc(dt) || DamageImmune(dt) || lh < (c.enemies.size() == 1 ? 68.0f : 80.0f))
            return false;
        return RDruOffense(c, dt);
    }

    HealerSpec const SPEC_DRUID_RESTO = {&KIT_DRUID_RESTO, 0, &RDruEmergency, &RDruHeal, &RDruUtility, &RDruDamage};
}  // namespace BrainImpl
