/*
 * mod-bot-tactics - PvP brain: Restoration druid = HEALER role + KIT_DRUID_RESTO + these hooks (druid helpers in
 * SpecDruidBalance.h). HoTs on the move (Rejuvenation, Lifebloom on the partner under pressure, Wild Growth),
 * Swiftmend, Nature's Swiftness + Healing Touch, Nourish / Regrowth when the cast can finish, Barkskin, self-peel
 * Cyclone / Entangling Roots / Nature's Grasp, shifting out of roots, Remove Curse / Abolish Poison priorities,
 * Innervate, Tree of Life, fake cast (Nourish started and cancelled).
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

    bool RDruEmergency(Ctx& c, Player* low, Player* onMe, Player* partner)
    {
        Player* bot = c.bot;
        float lh = Hp(low), hp = Hp(bot);
        bool attacked = onMe || AttackersOf(c, bot);
        RacialSustain(c, attacked);
        if (attacked && hp < 65.0f)
            Cast(c, bot, B_BARKSKIN, "barkskin", true);
        // rooted with a melee on us: shift out (Cat Form), Tree of Life comes back in Utility
        if (Rooted(bot) && !Controlled(bot) && (onMe || attacked) && DruidShiftFree(c, "shift out of root"))
            return true;
        if (bot->GetShapeshiftForm() == FORM_CAT && c.now - DruidOf(c).shiftMs > 300)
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
        if (HealerDispel(c, B_ABOLISHPOISON, DM_POISON, low, partner))
            return true;
        // HoTs (instant, usable on the move)
        uint32 rj = Rank(c, B_REJUV);
        if (lh < 95.0f && rj && !low->HasAura(rj, bot->GetGUID()) && Cast(c, low, B_REJUV, "rejuvenation"))
            return true;
        // Lifebloom on whoever a melee is on (3 stacks)
        // (a teammate only: on ourselves in a duel Lifebloom was 25 casts per round vs a Sub rogue and the mana sink of our
        // losses, 11-5; the old druid casts none and wins 12-4 with Rejuvenation, Wild Growth, Roots and Wrath / Starfire)
        Player* pressed = partner && partner != bot && MeleeOn(c, partner, 8.0f) ? partner : nullptr;
        if (pressed)
        {
            Aura* lb = pressed->GetAura(Rank(c, B_LIFEBLOOM), bot->GetGUID());
            // 3 stacks only while the target is hurt; a healthy one keeps 1 rolling (casters35 Resto vs Sub rogue: 35 Lifeblooms
            // per lost duel, OOM - 7-8 vs old 12-4)
            uint8 want = Hp(pressed) < 80.0f ? 3 : 1;
            if ((!lb || lb->GetStackAmount() < want || (lb->GetDuration() < 1500 && Hp(pressed) < 90.0f)) &&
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
        if (100.0f * bot->GetPower(POWER_MANA) / std::max<uint32>(1, bot->GetMaxPower(POWER_MANA)) < 40.0f)
            return false;  // mana for heals first
        uint32 tree = Rank(c, B_TREE);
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
            return true;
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
        if (HealerFakeCast(c, low, B_NOURISH))
            return true;
        if (lh < (c.enemies.size() == 1 ? 80.0f : 92.0f) && wantStill && CastSafe(c, 1600) && Cast(c, low, B_NOURISH, "nourish top-up"))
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
        if (tree && !bot->HasAura(tree) && Hp(low) < (c.enemies.size() == 1 ? 45.0f : 80.0f) && Cast(c, bot, B_TREE, "tree of life"))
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
