/*
 * mod-bot-tactics - PvP brain: Restoration shaman = HEALER role + KIT_SHAMAN_RESTO + these hooks (shaman helpers in
 * SpecShamanEle.h). Wind Shear on heals / CC casts, Grounding vs a CC at us / the partner, Tremor vs fear, Earthbind +
 * Frost Shock self-peel, Hex on the melee on us, Nature's Swiftness + Healing Wave, Riptide, Earth Shield on the
 * partner under pressure, Chain Heal when both are hurt, Lesser Healing Wave, Mana Tide, Cleanse Spirit, Purge,
 * fake cast (Lesser Healing Wave started and cancelled).
 */

namespace BrainImpl
{
    Kit MakeRestoShamanKit()
    {
        Kit k;
        k.interrupt[0] = E_SHEAR;
        k.ccShort = E_HEX;
        k.slowRanged = E_FROSTSHOCK;
        k.slowAoe = E_EARTHBIND;
        return k;
    }
    Kit const KIT_SHAMAN_RESTO = MakeRestoShamanKit();

    bool RShamEmergency(Ctx& c, Player* low, Player* onMe, Player* partner)
    {
        Player* bot = c.bot;
        float lh = Hp(low), hp = Hp(bot);
        if (InterruptReflex(c, KIT_SHAMAN_RESTO, "wind shear"))
            return true;
        RacialSustain(c, onMe != nullptr);
        if (100.0f * bot->GetPower(POWER_MANA) / std::max<uint32>(1, bot->GetMaxPower(POWER_MANA)) < 35.0f && Cast(c, bot, E_MANATIDE, "mana tide totem"))
            return true;
        if (lh < 35.0f)
        {
            if (!bot->HasAura(E_NS))
                Cast(c, bot, E_NS, "nature's swiftness", true);
            if (bot->HasAura(E_NS) && Cast(c, low, E_HW, "healing wave (ns)"))
                return true;
            Cast(c, bot, E_TIDALFORCE, "tidal force", true);
        }
        if (lh < (c.enemies.size() == 1 ? 65.0f : 80.0f) && Cast(c, low, E_RIPTIDE, "riptide"))
            return true;
        // self-peel: Earthbind / Frost Shock the melee on us, Hex it when we are low
        if (onMe)
        {
            bool lone = c.enemies.size() == 1 && hp > 40.0f;  // a slowed melee makes the healer layer kite (casters54 vs Sub rogue: 39 kites, OOM at 60 s, 2-30): fight it instead
            if (!lone && !Slowed(onMe) && Cast(c, bot, E_EARTHBIND, "earthbind totem"))
                return true;
            if (!lone && !Slowed(onMe) && Cast(c, onMe, E_FROSTSHOCK, "frost shock (self-peel)"))
                return true;
            if (hp < 55.0f && !Controlled(onMe) && !InBreakableCc(onMe) && BtPvp::DrAllows(onMe, Rank(c, E_HEX)) &&
                CastSafe(c, 1700) && Cast(c, onMe, E_HEX, "hex (self-peel)"))
                return true;
        }
        // the partner under pressure: Earth Shield on it, Frost Shock its melee
        Player* pt = partner && partner != bot ? partner : bot;
        uint32 es = Rank(c, E_EARTHSHIELD);
        Player* esOn = (onMe && (!partner || !MeleeOn(c, partner, 8.0f))) ? bot : pt;
        if (es && !esOn->HasAura(es, bot->GetGUID()) && (esOn != bot || !onMe || c.now - ShamOf(c).shieldMs > 25000) &&
            Cast(c, esOn, E_EARTHSHIELD, "earth shield"))
        {
            ShamOf(c).shieldMs = c.now;
            return true;
        }
        if (partner && partner != bot)
            if (Player* onP = MeleeOn(c, partner, 6.0f))
                if (Hp(partner) < 70.0f && !Slowed(onP) && Cast(c, onP, E_FROSTSHOCK, "frost shock (peel)"))
                    return true;
        // Grounding / Tremor / Cleanse Spirit (CC first) - the shaman utility
        if (HealerDispel(c, E_CLEANSE, DM_CURSE | DM_POISON | DM_DISEASE, low, partner))
            return true;
        for (Player* a : c.allies)
            if (Player* caster = CastingAt(c, a, true))
            {
                (void)caster;
                if (Dist(bot, a) < 20.0f && Cast(c, bot, E_GROUNDING, "grounding totem"))
                    return true;
            }
        for (Player* a : c.allies)
            if ((a->HasAuraType(SPELL_AURA_MOD_FEAR) || a->HasAuraType(SPELL_AURA_MOD_CHARM)) && Dist(bot, a) < 25.0f &&
                Cast(c, bot, E_TREMOR, "tremor totem"))
                return true;
        return false;
    }

    bool RShamHeal(Ctx& c, Player* low, Player* onMe, Player* partner, bool wantStill)
    {
        Player* bot = c.bot;
        float lh = Hp(low);
        int hurt = 0;
        for (Player* a : c.allies)
            if (Hp(a) < 80.0f)
                ++hurt;
        if (hurt >= 2 && CastSafe(c, 2100) && Cast(c, low, E_CHAINHEAL, "chain heal"))
            return true;
        if (lh < 50.0f && wantStill && !onMe && CastSafe(c, 2600) && Cast(c, low, E_HW, "healing wave"))
            return true;
        if (lh < 80.0f && CastSafe(c, 1600) && Cast(c, low, E_LHW, "lesser healing wave"))
            return true;
        if (HealerFakeCast(c, low, E_LHW))
            return true;
        if (lh < 92.0f && wantStill && CastSafe(c, 2100) && Cast(c, low, E_CHAINHEAL, "chain heal top-up"))
            return true;
        // duel vs a caster: keep the instant shocks going while we hold up (casters17 Resto vs Frost mage: 0 damage in
        // 133 s - the Damage hook needs the team above 60% and the mage never let us get there)
        if (c.enemies.size() == 1 && lh >= 50.0f)
        {
            Player* e = c.enemies[0];
            uint32 fs = Rank(c, E_FLAMESHOCK);
            if (!InBreakableCc(e) && !DamageImmune(e))
            {
                if (fs && !e->HasAura(fs, bot->GetGUID()) && Cast(c, e, E_FLAMESHOCK, "flame shock (duel)"))
                    return true;
                if (lh >= 65.0f && Cast(c, e, E_EARTHSHOCK, "earth shock (duel)"))
                    return true;
            }
        }
        // trained but healthy: offense on the melee with the instant shocks (casters14p Holy priest: healers that only
        // top up under a melee wand or idle until the timeout)
        if (onMe && Hp(bot) >= 70.0f && lh >= 70.0f && !InBreakableCc(onMe) && !DamageImmune(onMe))
        {
            uint32 fs = Rank(c, E_FLAMESHOCK);
            if (fs && !onMe->HasAura(fs, bot->GetGUID()) && Cast(c, onMe, E_FLAMESHOCK, "flame shock (trained)"))
                return true;
            // Lava Burst into our Flame Shock always crits (the old shaman's main damage vs the warrior)
            if (fs && onMe->HasAura(fs, bot->GetGUID()) && CastSafe(c, 2000) && Cast(c, onMe, E_LVB, "lava burst (trained)"))
                return true;
            if (Cast(c, onMe, E_EARTHSHOCK, "earth shock (trained)"))
                return true;
            if (CastSafe(c, 2600) && Cast(c, onMe, E_LB, "lightning bolt (trained)"))
                return true;
        }
        if (onMe && Hp(bot) < 92.0f && CastSafe(c, 1600) && Cast(c, bot, E_LHW, "lesser healing wave self (trained)"))
            return true;
        return false;
    }

    bool RShamUtility(Ctx& c, Player* low, Player* partner, Player* dt)
    {
        Player* bot = c.bot;
        float mana = 100.0f * bot->GetPower(POWER_MANA) / std::max<uint32>(1, bot->GetMaxPower(POWER_MANA));
        if (mana < 40.0f && Cast(c, bot, E_MANATIDE, "mana tide totem"))
            return true;
        return ShamanUtility(c, MeleeOn(c, bot, 7.0f), mana, true);
    }

    bool RShamDamage(Ctx& c, Player* dt, float lh, bool wantStill)
    {
        Player* bot = c.bot;
        if (!dt || InBreakableCc(dt) || DamageImmune(dt))
            return false;
        uint32 fs = Rank(c, E_FLAMESHOCK);
        if (fs && !dt->HasAura(fs, bot->GetGUID()) && Cast(c, dt, E_FLAMESHOCK, "flame shock"))
            return true;
        if (fs && dt->HasAura(fs, bot->GetGUID()) && lh >= 70.0f && CastSafe(c, 2000) && Cast(c, dt, E_LVB, "lava burst (team safe)"))
            return true;
        if (wantStill && lh >= 80.0f && CastSafe(c, 2600) && Cast(c, dt, E_LB, "lightning bolt (team safe)"))
            return true;
        // an interrupt held on us: the instant shocks still hit
        if (lh >= 80.0f && Dist(bot, dt) < 20.0f && Cast(c, dt, E_EARTHSHOCK, "earth shock (team safe)"))
            return true;
        return false;
    }

    HealerSpec const SPEC_SHAMAN_RESTO = {&KIT_SHAMAN_RESTO, 0, &RShamEmergency, &RShamHeal, &RShamUtility, &RShamDamage};
}  // namespace BrainImpl
