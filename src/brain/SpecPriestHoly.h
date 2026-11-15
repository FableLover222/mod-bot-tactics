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
        if (lh < 28.0f && Cast(c, low, HP_GS, "guardian spirit"))
            return true;
        if (Hp(bot) < 35.0f && (onMe || AttackersOf(c, bot)) && Cast(c, bot, HP_DESPERATE, "desperate prayer"))
            return true;
        // Surge of Light: a free instant Flash Heal
        if (bot->HasAura(HP_SURGE) && lh < 90.0f && Cast(c, low, P_FLASH, "flash heal (surge)"))
            return true;
        if (lh < 45.0f && Cast(c, low, HP_COH, "circle of healing (low)"))
            return true;
        RacialSustain(c, onMe != nullptr);
        // the Disc emergency layer, shields included: the old priest shields ~6x per round vs a rogue and wins 32-0
        return DiscEmergency(c, low, onMe, partner);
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
        if ((hurt >= 2 || (lh < 65.0f && (onMe || MeleeOn(c, low, 6.0f))) || lh < 45.0f) && Cast(c, low, HP_COH, "circle of healing"))
            return true;
        if (lh < 85.0f && !low->HasAura(Rank(c, P_RENEW), bot->GetGUID()) && (onMe || MeleeOn(c, low, 6.0f)) &&
            Cast(c, low, P_RENEW, "renew (trained)"))
            return true;
        // both of us hurt: Binding Heal
        if (low != bot && Hp(bot) < 80.0f && lh < 75.0f && CastSafe(c, 1600) && Cast(c, low, HP_BINDING, "binding heal"))
            return true;
        if (lh < 70.0f && wantStill && CastSafe(c, 2600) && !onMe && Cast(c, low, HP_GREATER, "greater heal"))
            return true;
        if (lh < (onMe ? 55.0f : 75.0f) && CastSafe(c, 1600) && Cast(c, low, P_FLASH, "flash heal"))
            return true;
        bool pomUp = false;
        for (Player* a : c.allies)
            if (a->HasAura(P_POM_BUFF))
                pomUp = true;
        // PoM only when someone is hurt: under a melee its charges go in seconds and every recast is ~15% of base mana
        // (casters29 Holy vs Sub rogue: 10 PoMs per lost duel, OOM at 75 s; the old priest 5)
        if (!pomUp && lh < 85.0f && Cast(c, MeleeOn(c, low, 6.0f) ? low : (partner ? partner : bot), P_POM, "prayer of mending"))
            return true;
        if (lh < 92.0f && !low->HasAura(Rank(c, P_RENEW), bot->GetGUID()) && Cast(c, low, P_RENEW, "renew"))
            return true;
        if (lh < 88.0f && !onMe && wantStill && CastSafe(c, 1600) && Cast(c, low, P_FLASH, "flash heal top-up"))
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
        if (onMe && myMana > 20.0f && Hp(bot) >= 60.0f && lh >= 60.0f && !InBreakableCc(onMe) && !DamageImmune(onMe))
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
        if (dt && !InBreakableCc(dt) && wantStill && CastSafe(c, 2200) && Cast(c, dt, HP_HOLYFIRE, "holy fire"))
            return true;
        return DiscDamage(c, dt, lh, wantStill);
    }

    HealerSpec const SPEC_PRIEST_HOLY = {&KIT_HOLY, SPELL_SCHOOL_MASK_SHADOW, &HolyEmergency, &HolyHeal, &HolyUtility,
                                         &HolyDamage};
}  // namespace BrainImpl
