/*
 * mod-bot-tactics - PvP brain: Holy priest = HEALER role + KIT_HOLY + these hooks. Reuses the Disc emergency layer
 * (Scream peel with the coach announce, PW:Shield, Fear Ward, teammate / self CC dispel, Mind Blast bait = the fake
 * cast) and adds Guardian Spirit, Desperate Prayer, Circle of Healing, Binding Heal, Greater Heal, Surge of Light,
 * Silence-free self-peel (Psychic Scream), Hymn of Hope / Shadowfiend for mana, Holy Fire / Smite when safe.
 * Also holds the healer helpers shared with the other healer specs (HealerSpec files after this one).
 */

namespace BrainImpl
{
    enum : uint32
    {
        HP_GS = 47788, HP_DESPERATE = 19236, HP_COH = 34861, HP_BINDING = 32546, HP_GREATER = 2060, HP_HOLYFIRE = 14914,
        HP_HYMN_HOPE = 64901, HP_SURGE = 33151, HP_SERENDIPITY = 63735
    };

    // dispel types as a bitmask of (1 << DISPEL_x)
    constexpr uint32 DM_MAGIC = 1u << DISPEL_MAGIC, DM_CURSE = 1u << DISPEL_CURSE, DM_DISEASE = 1u << DISPEL_DISEASE,
                     DM_POISON = 1u << DISPEL_POISON;

    // A harmful aura we can dispel on u: ccOnly = a control / root / silence / heavy snare only
    bool HarmfulDispellable(Unit* u, uint32 mask, bool ccOnly)
    {
        for (auto const& kv : u->GetAppliedAuras())
        {
            if (kv.second->IsPositive())
                continue;
            SpellInfo const* si = kv.second->GetBase()->GetSpellInfo();
            if (si->Dispel >= 32 || !(mask & (1u << si->Dispel)))
                continue;
            if (!ccOnly)
                return true;
            if (BtPvp::IsCcSpell(si) || si->HasAura(SPELL_AURA_MOD_STUN) || si->HasAura(SPELL_AURA_MOD_FEAR) ||
                si->HasAura(SPELL_AURA_MOD_SILENCE) || si->HasAura(SPELL_AURA_MOD_ROOT) || si->HasAura(SPELL_AURA_MOD_CONFUSE) ||
                si->HasAura(SPELL_AURA_MOD_PACIFY_SILENCE) || si->HasAura(SPELL_AURA_MOD_DECREASE_SPEED))
                return true;
        }
        return false;
    }

    // a dispellable healing reduction on u (Wound Poison: SPELL_AURA_MOD_HEALING_PCT, poison)
    bool HealReductionDispellable(Unit* u, uint32 mask)
    {
        for (auto const& kv : u->GetAppliedAuras())
        {
            if (kv.second->IsPositive())
                continue;
            SpellInfo const* si = kv.second->GetBase()->GetSpellInfo();
            if (si->Dispel < 32 && (mask & (1u << si->Dispel)) && si->HasAura(SPELL_AURA_MOD_HEALING_PCT))
                return true;
        }
        return false;
    }

    // A control on ourselves worth a GCD: stun / fear / silence / root / confuse / polymorph; a snare only with a melee next to us
    // (casters35 Holy paladin vs Frost mage: 22 "dispel self" per duel on Frostbolt / Mirror Image snares, no heals, dead at 44 s)
    bool SelfDispelWorth(Ctx& c, uint32 mask)
    {
        bool meleeNear = MeleeOn(c, c.bot, 8.0f) != nullptr;
        for (auto const& kv : c.bot->GetAppliedAuras())
        {
            if (kv.second->IsPositive())
                continue;
            SpellInfo const* si = kv.second->GetBase()->GetSpellInfo();
            if (si->Dispel >= 32 || !(mask & (1u << si->Dispel)))
                continue;
            if (si->HasAura(SPELL_AURA_MOD_STUN) || si->HasAura(SPELL_AURA_MOD_FEAR) || si->HasAura(SPELL_AURA_MOD_SILENCE) ||
                si->HasAura(SPELL_AURA_MOD_ROOT) || si->HasAura(SPELL_AURA_MOD_CONFUSE) || si->HasAura(SPELL_AURA_MOD_PACIFY_SILENCE) ||
                si->HasAura(SPELL_AURA_TRANSFORM))
                return true;
            if (meleeNear && si->HasAura(SPELL_AURA_MOD_DECREASE_SPEED))
                return true;
        }
        return false;
    }

    // Dispel priorities shared by the healers: a hard CC on the partner first (it costs the team the most), then a
    // CC / root on ourselves (when we can act), then a lighter debuff on whoever is low.
    bool HealerDispel(Ctx& c, uint32 spell, uint32 mask, Player* low, Player* partner)
    {
        Player* bot = c.bot;
        if (!Rank(c, spell))
            return false;
        if (partner && partner != bot && Hp(low) > 25.0f && HarmfulDispellable(partner, mask, true) &&
            Cast(c, partner, spell, "dispel partner cc"))
            return true;
        if (!Controlled(bot) && SelfDispelWorth(c, mask) && Cast(c, bot, spell, "dispel self"))
            return true;
        // a healing reduction (Wound Poison) on someone who needs heals: off (owner feedback 2026-11-14: Wound Poison killed
        // the healer). Only the paladin / shaman / druid poison dispels reach it; Mortal Strike is not dispellable.
        for (Player* a : {low, partner, bot})
            if (a && Hp(a) < 80.0f && !Controlled(bot) && HealReductionDispellable(a, mask) && Cast(c, a, spell, "dispel healing reduction"))
                return true;
        return false;
    }

    // Fake cast for healers without a second school: start a short heal while an interrupt is ready in reach; the
    // healer layer cancels it next tick (interrupt threat) - a kick that goes out lands on nothing.
    bool HealerFakeCast(Ctx& c, Player* low, uint32 spell)
    {
        BotState& s = *c.s;
        if (Hp(low) > 85.0f || Hp(low) < 35.0f || c.now - s.lastBaitMs < 6000)
            return false;
        Player* thr = InterruptThreat(c, 1600);
        if (!thr || InBreakableCc(thr))
            return false;
        if (Cast(c, low, spell, "fake cast"))
        {
            s.lastBaitMs = c.now;
            return true;
        }
        return false;
    }

    // ---- Holy priest R1 (FABLE_HPRIEST_R1.md; keys hpriest.*, all default 0 = the behaviour before) -------------------
    // Evidence: 752 Holy duels 11-16 .. 11-19 (no brain 2v2 with a Holy priest exists yet). Every loss ends dry: vs Arms
    // 68 of 68 losses below 15% mana (first below 10% at 64 s), rogue 29 of 29, Frost mage 39 of 47. Per duel vs Arms:
    // PW:Shield 5.2 (31% of the bar), Renew 4.8 (21%), Prayer of Mending 5.0 (19%), bait Mind Blast 4.4 (19%; 4.3 ran to
    // the end, the warrior kicked none), Circle of Healing 3.6 on one target (19%; ~2k healing for 21% of base mana,
    // a Renew gives three times that for 17%), Guardian Spirit at 25% HP / 10% mana at 70 s (34 of 52 died inside it).
    struct HolyMem
    {
        uint32 snareDispelMs = 0;  // hpriest.cleanse bit 2: last Dispel Magic on a partner's snare
    };
    std::mutex g_holyLock;
    std::unordered_map<uint64, HolyMem> g_holy;
    HolyMem& HolyOf(Ctx& c)
    {
        std::lock_guard<std::mutex> lock(g_holyLock);
        return g_holy[c.bot->GetGUID().GetRawValue()];
    }

    // Serendipity stacks (Flash Heal / Binding Heal: -12% Greater Heal / Prayer of Healing cast time each, 3 max)
    uint32 HolySerendipity(Player* bot)
    {
        for (uint32 id : {63731u, 63735u, 63734u})
            if (Aura* a = bot->GetAura(id))
                return a->GetStackAmount();
        return 0;
    }

    // hpriest.mana bit 8: a team fight and we are short of mana - no filler damage (the wand stays)
    bool HolyPoor(Ctx& c)
    {
        return (uint32(Pm(c, PRM_HPRIEST_MANA)) & 8u) && c.enemies.size() > 1 && c.allies.size() > 1 &&
               ManaPct(c.bot) < Pm(c, PRM_HPRIEST_FILLER_MANA);
    }

    // hpriest.gs: Guardian Spirit (+40% healing taken for 10 s, a killing blow heals to 50% instead) while we still
    // have the mana to heal into it. Before: below 28% only - in the duels that was at 10% mana, as a last gasp.
    // Retail 3.3.5: 3 min cooldown (glyph: 1 min when it is not consumed); used on the burst, not after it.
    bool HolyGuardian(Ctx& c)
    {
        if (Pm(c, PRM_HPRIEST_GS) < 0.5f || !Rank(c, HP_GS) || !Ready(c, Rank(c, HP_GS)))
            return false;
        Player* bot = c.bot;
        if (ManaPct(bot) < 8.0f)
            return false;  // nothing to heal with: keep it as the death save (the 28% rule)
        for (Player* a : c.allies)
        {
            if (a != bot && (Dist(bot, a) >= 40.0f || !Los(bot, a)))
                continue;
            if (DamageImmune(a) || a->HasAura(HP_GS))
                continue;
            if (AttackersOf(c, a) <= 0 && !MeleeOn(c, a, 6.0f))
                continue;
            uint32 dg = DiscAllyDanger(c, a);
            if (Hp(a) < (dg ? Pm(c, PRM_HPRIEST_GS_BURST_HP) : Pm(c, PRM_HPRIEST_GS_HP)) &&
                Cast(c, a, HP_GS, dg ? "guardian spirit (burst / ally cc'd)" : "guardian spirit (early)"))
                return true;
        }
        return false;
    }

    // hpriest.cleanse. bit 1: Abolish Disease (12% of base mana, 20 s, takes one disease now and one every 5 s) on the
    // ally a death knight is on: its diseases carry Scourge Strike / Obliterate / Death Strike and come back one rune
    // at a time. Before: only on ourselves below 90%. bit 2: a melee partner snared by magic (Chains of Ice, Frostbolt,
    // Cone of Cold, Frost Shock, Slow) and out of reach of its target does no damage: Dispel Magic, at most every 6 s.
    // Before: only a hard CC / root was dispelled. Never with Unstable Affliction on it.
    bool HolyCleanse(Ctx& c, Player* low, Player* partner)
    {
        uint32 bits = uint32(Pm(c, PRM_HPRIEST_CLEANSE));
        if (!bits || Hp(low) <= 50.0f)
            return false;
        Player* bot = c.bot;
        float mana = ManaPct(bot);
        if ((bits & 1u) && mana > 20.0f && Rank(c, 552))
            for (Player* a : c.allies)
            {
                if (a->HasAura(552) || (a != bot && (Dist(bot, a) >= 40.0f || !Los(bot, a))))
                    continue;
                bool dkOn = false;
                for (Player* e : c.enemies)
                    if (e->getClass() == CLASS_DEATH_KNIGHT && !Controlled(e) && (e->GetVictim() == a || e->GetTarget() == a->GetGUID()))
                        dkOn = true;
                if (!dkOn)
                    continue;
                uint32 n = 0;
                for (auto const& kv : a->GetAppliedAuras())
                    if (!kv.second->IsPositive() && kv.second->GetBase()->GetSpellInfo()->Dispel == DISPEL_DISEASE)
                        ++n;
                if ((n >= 2 || (n == 1 && Hp(a) < 80.0f)) && Cast(c, a, 552, "abolish disease (death knight)"))
                    return true;
            }
        if ((bits & 2u) && partner && partner != bot && IsMeleeP(partner) && mana > 30.0f && !Controlled(partner))
        {
            HolyMem& m = HolyOf(c);
            Unit* v = partner->GetVictim();
            if (!v)
                v = ObjectAccessor::GetUnit(*partner, partner->GetTarget());
            if (c.now - m.snareDispelMs >= 6000 && v && v->IsAlive() && partner->IsHostileTo(v) && Dist(partner, v) > 8.0f)
            {
                bool snare = false, ua = false;
                for (auto const& kv : partner->GetAppliedAuras())
                {
                    Aura const* au = kv.second->GetBase();
                    SpellInfo const* si = au->GetSpellInfo();
                    if (kv.second->IsPositive() || si->Dispel != DISPEL_MAGIC)
                        continue;
                    if (sSpellMgr->GetFirstSpellInChain(si->Id) == 30108)
                        ua = true;
                    else if (si->HasAura(SPELL_AURA_MOD_DECREASE_SPEED) && au->GetDuration() > 2000)
                        snare = true;
                }
                if (snare && !ua && Cast(c, partner, P_DISPEL, "dispel partner snare"))
                {
                    m.snareDispelMs = c.now;
                    return true;
                }
            }
        }
        return false;
    }

    // hpriest.mana bit 4: our Hymn of Hope ends early when its window does (RoleHealer never cancels a positive
    // channel): an ally below 55%, an ally CC'd under attack / bursted, an enemy DPS on us, a melee kick in reach.
    bool HolyRegenAbortChannel(Ctx& c, Spell* ch)
    {
        Player* bot = c.bot;
        if (bot->getClass() != CLASS_PRIEST || !(uint32(Pm(c, PRM_HPRIEST_MANA)) & 4u) || AiFactory::GetPlayerSpecTab(bot) != 1)
            return false;
        if (!ch || sSpellMgr->GetFirstSpellInChain(ch->GetSpellInfo()->Id) != HP_HYMN_HOPE)
            return false;
        return !DiscSafeWindow(c, 55.0f, false) || InterruptThreat(c, 600, true) != nullptr;
    }

    Kit MakeHolyPriestKit()
    {
        Kit k;
        k.ccShort = P_SCREAM;
        k.allySave = HP_GS;
        k.immunityBreak = P_MASSDISPEL;
        return k;
    }
    Kit const KIT_HOLY = MakeHolyPriestKit();

    bool HolyEmergency(Ctx& c, Player* low, Player* onMe, Player* partner)
    {
        Player* bot = c.bot;
        float lh = Hp(low);
        uint32 const mn = uint32(Pm(c, PRM_HPRIEST_MANA));
        uint32 const hl = uint32(Pm(c, PRM_HPRIEST_HEAL));
        if (HolyGuardian(c))
            return true;
        if (lh < 28.0f && Cast(c, low, HP_GS, "guardian spirit"))
            return true;
        if (Hp(bot) < 35.0f && (onMe || AttackersOf(c, bot)) && Cast(c, bot, HP_DESPERATE, "desperate prayer"))
            return true;
        // Surge of Light: a free instant Flash Heal
        if (bot->HasAura(HP_SURGE) && lh < 90.0f && Cast(c, low, P_FLASH, "flash heal (surge)"))
            return true;
        // hpriest.heal bit 1: not on one target from here (the Heal step decides, it knows whether a cast is possible)
        int hurtNow = 0;
        for (Player* a : c.allies)
            if (Hp(a) < 85.0f)
                ++hurtNow;
        if (lh < 45.0f && (!(hl & 1u) || hurtNow >= 2) && Cast(c, low, HP_COH, "circle of healing (low)"))
            return true;
        RacialSustain(c, onMe != nullptr);
        // hpriest.mana bit 1: the Disc layer's bait is a full-price Mind Blast (17% of base mana, ~4.5% of our bar) into a
        // ready interrupt. Holy duels vs Arms: 4.4 per duel, 4.3 ran to the end, 0 kicked = 19% of the bar; vs rogue 5.6
        // started, 0.35 kicked. Without it the fake cast is the stopped Flash Heal at the end of the Heal step (free).
        // (the Disc layer baits only 4 s after the last bait: the time stamp is moved for the call and put back)
        BotState& s = *c.s;
        uint32 const baitMs = s.lastBaitMs;
        if (mn & 1u)
            s.lastBaitMs = c.now;
        // the Disc emergency layer, shields included: the old priest shields ~6x per round vs a rogue and wins 32-0
        bool const r = DiscEmergency(c, low, onMe, partner);
        if (mn & 1u)
            s.lastBaitMs = baitMs;
        return r;
    }

    bool HolyHeal(Ctx& c, Player* low, Player* onMe, Player* partner, bool wantStill)
    {
        Player* bot = c.bot;
        float lh = Hp(low);
        int hurt = 0;
        for (Player* a : c.allies)
            if (Hp(a) < 85.0f)
                ++hurt;
        // Circle of Healing is an instant: in a duel it is our best heal under a melee (casters14p: Holy vs Arms 0-16,
        // 55 wand shots and no cast heal per duel - every cast heal waited for the warrior's Pummel)
        // (single-target only under a melee or when low: casters24 world vs MM hunter cast 174 CoH + 209 Flash Heals and
        // lost 11-21, the old priest healed with Greater Heal and won 20-12)
        // (casters42 world vs Sub rogue: 158 CoH + 180 Flash Heals per 32 rounds, OOM, 25-7; the old priest 7 CoH / no Flash,
        // 181 PW:Shields, 120 Screams, 114 Holy Fires + 98 Smites and 32-0 - under a melee: shield, Scream, nuke)
        uint32 const mn = uint32(Pm(c, PRM_HPRIEST_MANA));
        uint32 const hl = uint32(Pm(c, PRM_HPRIEST_HEAL));
        float const manaNow = ManaPct(bot);
        // hpriest.mana bit 2: Shadowfiend as soon as we are below hpriest.fiend_mana and nobody is in danger (before: in
        // the Utility step, behind every heal); bit 4: Hymn of Hope in a safe window (nobody below 75%, no enemy DPS on
        // us, no melee within 15 yd - in a duel that is the time our Psychic Scream holds), ended by
        // HolyRegenAbortChannel. Retail 3.3.5: 3% of maximum mana per 2 s tick and +20% maximum mana, 6 min cooldown.
        if ((mn & 2u) && lh >= 50.0f && manaNow < Pm(c, PRM_HPRIEST_FIEND_MANA))
        {
            Player* ft = DamageTarget(c);
            if (ft && !InBreakableCc(ft) && !DamageImmune(ft) && Cast(c, ft, P_FIEND, "eco: shadowfiend"))
                return true;
        }
        if ((mn & 4u) && manaNow < Pm(c, PRM_HPRIEST_HYMN_MANA) && DiscSafeWindow(c, 75.0f, true) && !InterruptThreat(c, 3000) &&
            Cast(c, bot, HP_HYMN_HOPE, "eco: hymn of hope"))
            return true;
        if (HolyCleanse(c, low, partner))
            return true;
        // hpriest.heal bit 1: Circle of Healing on one target heals ~2k for 21% of base mana (Renew ~6k for 17%, Flash
        // Heal ~4k for 18%): only for two hurt allies; on one target only below 45% with our Renew already on it and no
        // cast possible (moving, or a kick in reach)
        bool const cohOne = (hl & 1u) ? (lh < 45.0f && low->HasAura(Rank(c, P_RENEW), bot->GetGUID()) && (!wantStill || !CastSafe(c, 1600)))
                                      : ((lh < 65.0f && (onMe || MeleeOn(c, low, 6.0f))) || lh < 45.0f);
        if ((hurt >= 2 || cohOne) && Cast(c, low, HP_COH, "circle of healing"))
            return true;
        bool pomUp = false;
        for (Player* a : c.allies)
            if (a->HasAura(P_POM_BUFF))
                pomUp = true;
        // hpriest.heal bit 4: above 50% the instants first - Prayer of Mending on whoever is hit, Renew - then the cast
        // heals (before: Flash Heal from 75%, Prayer of Mending and Renew behind it unless a melee was on the target)
        if ((hl & 4u) && lh >= 50.0f && lh < 85.0f)
        {
            bool const hit = MeleeOn(c, low, 6.0f) != nullptr || AttackersOf(c, low) > 0;
            if (!pomUp && !SpellStealer(c) && Cast(c, hit ? low : (partner ? partner : bot), P_POM, "prayer of mending (before flash)"))
                return true;
            if (!low->HasAura(Rank(c, P_RENEW), bot->GetGUID()) && Cast(c, low, P_RENEW, "renew (before flash)"))
                return true;
        }
        if (lh < 85.0f && !low->HasAura(Rank(c, P_RENEW), bot->GetGUID()) && (onMe || MeleeOn(c, low, 6.0f)) &&
            Cast(c, low, P_RENEW, "renew (trained)"))
            return true;
        // both of us hurt: Binding Heal
        if (low != bot && Hp(bot) < 80.0f && lh < 75.0f && CastSafe(c, 1600) && Cast(c, low, HP_BINDING, "binding heal"))
            return true;
        // hpriest.heal bit 2: two Serendipity stacks make Greater Heal a ~1.5 s cast (three: 1.3 s) that heals twice a
        // Flash Heal: it takes the Flash Heal slot below 60%, a melee on us or not; Inner Focus (free, +25% crit, no
        // GCD) goes on it - before, no Holy rule used Inner Focus (0.2 per duel)
        if ((hl & 2u) && lh < 60.0f && HolySerendipity(bot) >= 2 && CastSafe(c, 1600) && (wantStill || lh < 45.0f) &&
            Ready(c, Rank(c, HP_GREATER)))
        {
            if (Rank(c, 14751) && Ready(c, Rank(c, 14751)))
                Cast(c, bot, 14751, "inner focus (before greater heal)");
            if (Cast(c, low, HP_GREATER, "greater heal (serendipity)"))
                return true;
        }
        if (lh < 70.0f && wantStill && CastSafe(c, 2600) && !onMe && Cast(c, low, HP_GREATER, "greater heal"))
            return true;
        if (lh < (onMe ? 55.0f : 75.0f) && CastSafe(c, 1600) && Cast(c, low, P_FLASH, "flash heal"))
            return true;
        // PoM only when someone is hurt: under a melee its charges go in seconds and every recast is ~15% of base mana
        // (casters29 Holy vs Sub rogue: 10 PoMs per lost duel, OOM at 75 s; the old priest 5)
        if (!pomUp && lh < 85.0f && Cast(c, MeleeOn(c, low, 6.0f) ? low : (partner ? partner : bot), P_POM, "prayer of mending"))
            return true;
        if (lh < 92.0f && !low->HasAura(Rank(c, P_RENEW), bot->GetGUID()) && Cast(c, low, P_RENEW, "renew"))
            return true;
        // (hpriest.heal bit 4: no top-up in a team fight below 60% mana - Renew is on the target by now)
        if (lh < 88.0f && !onMe && wantStill && !((hl & 4u) && c.allies.size() > 1 && manaNow < 60.0f) && CastSafe(c, 1600) &&
            Cast(c, low, P_FLASH, "flash heal top-up"))
            return true;
        if (HealerFakeCast(c, low, P_FLASH))
            return true;
        // duel: keep our instant DoTs on the enemy while we hold up (the Damage hook needs us above 60% with no melee on us;
        // vs a caster that rarely happens - casters16 Holy vs Frost mage: 9k damage in 99 s)
        // (offense only with mana to spare: casters24 Holy vs Sub rogue went OOM at 44 s in its losses, 29-3 vs old 31-1)
        float myMana = 100.0f * bot->GetPower(POWER_MANA) / std::max<uint32>(1, bot->GetMaxPower(POWER_MANA));
        if (c.enemies.size() == 1 && lh >= 50.0f && myMana > 40.0f)
        {
            Player* e = c.enemies[0];
            // (no DoTs on a melee: a DoT blocks our Psychic Scream peel - the old priest screamed 3.8x per round)
            if (!InBreakableCc(e) && !DamageImmune(e) && !IsMeleeP(e))
            {
                if (!e->HasAura(Rank(c, P_SWP), bot->GetGUID()) && Cast(c, e, P_SWP, "sw:pain (duel)"))
                    return true;
                if (!e->HasAura(Rank(c, P_DEVOUR), bot->GetGUID()) && Cast(c, e, P_DEVOUR, "devouring plague (duel)"))
                    return true;
                // Holy Fire while we hold up (the old priest's main damage vs a hunter: ~3 per round)
                if (lh >= 65.0f && myMana > 50.0f && wantStill && !onMe && CastSafe(c, 2200) && Cast(c, e, HP_HOLYFIRE, "holy fire (duel)"))
                    return true;
            }
        }
        // trained but healthy: offense on the melee (Disc v114b) - instants, Mind Blast / Holy Fire when safe
        // (hpriest.mana bit 8: in a team fight below hpriest.filler_mana only the execute)
        if (onMe && myMana > 20.0f && Hp(bot) >= 60.0f && lh >= 60.0f && !InBreakableCc(onMe) && !DamageImmune(onMe) &&
            !(HolyPoor(c) && Hp(onMe) >= 35.0f))
        {
            if (Hp(onMe) < 30.0f && Cast(c, onMe, P_SWD, "sw:death (execute)"))
                return true;
            if (CastSafe(c, 1600) && Cast(c, onMe, P_MINDBLAST, "mind blast (trained offense)"))
                return true;
            if (CastSafe(c, 2200) && Cast(c, onMe, HP_HOLYFIRE, "holy fire (trained)"))
                return true;
            if (CastSafe(c, 2600) && Cast(c, onMe, P_SMITE, "smite (trained)"))
                return true;
        }
        if (onMe && CastSafe(c, 1600) && Hp(bot) < 92.0f && Cast(c, bot, P_FLASH, "flash heal self (trained)"))
            return true;
        return false;
    }

    bool HolyUtility(Ctx& c, Player* low, Player* partner, Player* dt)
    {
        Player* bot = c.bot;
        float mana = 100.0f * bot->GetPower(POWER_MANA) / std::max<uint32>(1, bot->GetMaxPower(POWER_MANA));
        if (mana < 35.0f && Hp(low) > 60.0f && !MeleeOn(c, bot, 10.0f) && CastSafe(c, 8000) && Cast(c, bot, HP_HYMN_HOPE, "hymn of hope"))
            return true;
        return DiscUtility(c, low, partner, dt);
    }

    bool HolyDamage(Ctx& c, Player* dt, float lh, bool wantStill)
    {
        // hpriest.mana bit 8: team fight, an enemy DPS alive, below hpriest.filler_mana: no Holy Fire / Smite / Mind
        // Blast / DoTs unless the target is below 35% - the Heal step needs the bar, the wand goes on
        if (HolyPoor(c) && !(dt && Hp(dt) < 35.0f))
            return false;
        if (dt && !InBreakableCc(dt) && wantStill && CastSafe(c, 2200) && Cast(c, dt, HP_HOLYFIRE, "holy fire"))
            return true;
        return DiscDamage(c, dt, lh, wantStill);
    }

    HealerSpec const SPEC_PRIEST_HOLY = {&KIT_HOLY, SPELL_SCHOOL_MASK_SHADOW, &HolyEmergency, &HolyHeal, &HolyUtility,
                                         &HolyDamage};
}  // namespace BrainImpl
