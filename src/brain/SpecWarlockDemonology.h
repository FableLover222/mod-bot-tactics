/*
 * mod-bot-tactics - PvP brain: Demonology warlock = RANGED role + the warlock layer (SpecWarlockAffliction.h) + this
 * rotation. Corruption / Immolate / curse, Metamorphosis when a melee sticks to us (Immolation Aura, Shadow Cleave)
 * or in the kill window, Demonic Empowerment, Soul Fire on Decimation, Incinerate on Molten Core, Shadow Bolt
 * filler. Immolate (fire) is the fake cast.
 */

namespace BrainImpl
{
    Kit const KIT_WARLOCK_DEMO = MakeWarlockKit();
    LockFlavor const FLAVOR_DEMO = {SPELL_SCHOOL_MASK_SHADOW, L_IMMO};

    bool DemoMaintain(Ctx& c, Player* tgt, Player* onMe, float mana)
    {
        if (LockReflexes(c, tgt, onMe, mana, FLAVOR_DEMO))
            return true;
        Player* bot = c.bot;
        uint32 meta = Rank(c, L_META);
        bool inMeta = meta && bot->HasAura(meta);
        // Metamorphosis: a melee on us we cannot shake, or the kill window
        if (!inMeta && ((onMe && Hp(bot) < 75.0f) || (tgt && Hp(tgt) < 40.0f && Dist(bot, tgt) < 15.0f)) &&
            Cast(c, bot, L_META, "metamorphosis"))
            return true;
        if (inMeta)
        {
            Player* close = MeleeOn(c, bot, 8.0f);
            Unit* hit = close ? close : (tgt && Dist(bot, tgt) < 8.0f ? tgt : nullptr);
            if (hit && !InBreakableCc(hit))
            {
                if (Cast(c, bot, L_IMMOAURA, "immolation aura"))
                    return true;
                if (Cast(c, hit, L_SHADOWCLEAVE, "shadow cleave"))
                    return true;
            }
            if (tgt && Dist(bot, tgt) > 8.0f && Dist(bot, tgt) < 25.0f && Hp(tgt) < 40.0f && Cast(c, tgt, L_DCHARGE, "demon charge"))
                return true;
        }
        if (bot->GetPet() && (onMe || (tgt && Hp(tgt) < 50.0f)) && Cast(c, bot, L_DEMEMP, "demonic empowerment"))
            return true;
        return false;
    }

    bool DemoRotation(Ctx& c, Unit* t, float mana, bool moving)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t))
            return false;
        if (LockDots(c, t, true, L_COA, "curse of agony"))
            return true;
        if (!moving)
        {
            uint32 immo = Rank(c, L_IMMO);
            if (immo && !t->HasAura(immo, bot->GetGUID()) && LockCast(c, t, L_IMMO, "immolate"))
                return true;
            if (bot->HasAura(LA_DECIMATION) && LockCast(c, t, L_SOULFIRE, "soul fire (decimation)"))
                return true;
            if (bot->HasAura(LA_MOLTENCORE) && LockCast(c, t, L_INCIN, "incinerate (molten core)"))
                return true;
            if (LockCast(c, t, L_SB, "shadow bolt"))
                return true;
            if (!MageCastOk(c, CastMsOf(c, L_SB)) && LockBait(c, t, FLAVOR_DEMO.baitSpell))
                return true;
        }
        for (Player* e : c.enemies)
            if (e != t && !InBreakableCc(e) && !DamageImmune(e) && Dist(bot, e) < 35.0f && Los(bot, e) &&
                LockDots(c, e, true, L_COA, "curse of agony (2nd)"))
                return true;
        if (mana < 60.0f && Hp(bot) > 70.0f && Cast(c, bot, L_LIFETAP, "life tap (moving)"))
            return true;
        return false;
    }

    RangedSpec const SPEC_WARLOCK_DEMO = {&KIT_WARLOCK_DEMO, &DemoRotation, nullptr, &DemoMaintain, nullptr};
}  // namespace BrainImpl
