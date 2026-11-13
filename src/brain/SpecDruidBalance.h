/*
 * mod-bot-tactics - PvP brain: Balance druid = RANGED role + KIT_DRUID_BALANCE + these hooks.
 * Moonfire / Insect Swarm on the move (the kite), Starfire / Wrath by Eclipse when the cast can finish, Typhoon and
 * Nature's Grasp on a melee next to us, Entangling Roots then kite, Cyclone with DR (kill window / duel reset),
 * Starfall when no breakable CC is near, Barkskin, Innervate, shifting out of roots (Cat Form, then Moonkin again).
 */

namespace BrainImpl
{
    enum : uint32
    {
        B_WRATH = 5176, B_STARFIRE = 2912, B_MOONFIRE = 8921, B_SWARM = 5570, B_STARFALL = 48505, B_TYPHOON = 50516,
        B_CYCLONE = 33786, B_ROOTS = 339, B_MOONKIN = 24858, B_BARKSKIN = 22812, B_INNERVATE = 29166,
        B_GRASP = 16689, B_TREANTS = 33831, B_FAERIE = 770, B_CAT = 768, B_REJUV = 774, B_REGROWTH = 8936,
        B_HT = 5185, B_NOURISH = 50464, B_LIFEBLOOM = 33763, B_SWIFTMEND = 18562, B_WILDGROWTH = 48438,
        B_REMOVECURSE = 2782, B_ABOLISHPOISON = 2893, B_NS = 17116, B_TREE = 33891, B_BASH = 5211, B_BEAR = 5487,
        B_THORNS = 467,
        BA_SOLAR = 48517, BA_LUNAR = 48518
    };

    Kit MakeBalanceKit()
    {
        Kit k;
        k.ccHealer[0] = B_CYCLONE;
        k.burst[0] = B_TREANTS;
        return k;
    }
    Kit const KIT_DRUID_BALANCE = MakeBalanceKit();

    struct DruidMem
    {
        uint32 ccMs = 0;
        uint32 shiftMs = 0;
    };
    std::mutex g_druidLock;
    std::unordered_map<uint64, DruidMem> g_druid;
    DruidMem& DruidOf(Ctx& c)
    {
        std::lock_guard<std::mutex> lock(g_druidLock);
        return g_druid[c.bot->GetGUID().GetRawValue()];
    }

    // Shapeshift out of a root / snare: any form change frees us (Cat Form, instant); the caller's form comes back next.
    bool DruidShiftFree(Ctx& c, char const* why)
    {
        DruidMem& dm = DruidOf(c);
        if (c.now - dm.shiftMs < 1500)
            return false;
        if (Cast(c, c.bot, B_CAT, why))
        {
            dm.shiftMs = c.now;
            return true;
        }
        return false;
    }

    // Cyclone / Roots on a unit when the cast can finish (DR, no DoT of ours on a Roots target is not needed)
    bool DruidCc(Ctx& c, Player* e, uint32 spell, char const* why, bool selfPeel = false)
    {
        DruidMem& dm = DruidOf(c);
        if (c.now - dm.ccMs < 1500 || InBreakableCc(e) || Controlled(e) || !BtPvp::DrAllows(e, Rank(c, spell)) ||
            (selfPeel ? InterruptThreat(c, CastMsOf(c, spell) + 200) != nullptr : !MageCastOk(c, CastMsOf(c, spell))))
            return false;
        if (Cast(c, e, spell, why))
        {
            dm.ccMs = c.now;
            return true;
        }
        return false;
    }

    bool BalanceMaintain(Ctx& c, Player* tgt, Player* onMe, float mana)
    {
        Player* bot = c.bot;
        float hp = Hp(bot);
        bool attacked = AttackersOf(c, bot) > 0 || onMe;
        if (CasterInFlight(c, 0))
            return true;
        RacialSustain(c, attacked);
        // out of the form we left for a root: back into Moonkin
        uint32 mk = Rank(c, B_MOONKIN);
        bool inCat = bot->GetShapeshiftForm() == FORM_CAT;
        if (Rooted(bot) && !Controlled(bot) && (MeleeOn(c, bot, 12.0f) || attacked) && DruidShiftFree(c, "shift out of root"))
            return true;
        if (mk && !bot->HasAura(mk) && (inCat ? c.now - DruidOf(c).shiftMs > 300 : true) && Cast(c, bot, B_MOONKIN, "moonkin form"))
            return true;
        // Barkskin (off the GCD) when hit hard
        if (attacked && hp < 60.0f)
            Cast(c, bot, B_BARKSKIN, "barkskin", true);
        // Typhoon / Nature's Grasp on a free melee next to us
        if (Player* m = MeleeOn(c, bot, 9.0f))
            if (!Rooted(m) && !InBreakableCc(m))
            {
                if (Cast(c, m, B_TYPHOON, "typhoon"))
                {
                    c.s->kiteUntil = c.now + 2000;
                    return true;
                }
                uint32 ng = Rank(c, B_GRASP);
                if (ng && !bot->HasAura(ng) && Cast(c, bot, B_GRASP, "nature's grasp"))
                    return true;
            }
        // Entangling Roots a free melee at range (then the kite opens), Cyclone the melee on us when low
        for (Player* e : c.enemies)
            if (IsMeleeP(e) && !Rooted(e) && !Controlled(e) && !e->HasAura(A_HOF) && Dist(bot, e) > 8.0f && Dist(bot, e) < 25.0f &&
                DruidCc(c, e, B_ROOTS, "entangling roots"))
                return true;
        if (onMe && hp < 50.0f && DruidCc(c, onMe, B_CYCLONE, "cyclone (self-peel)", true))
            return true;
        // Cyclone: team kill window on the healer / the other enemy
        if (c.enemies.size() >= 2 && tgt && Hp(tgt) < 50.0f)
            for (Player* e : c.enemies)
                if (e != tgt && IsHealerP(e) && DruidCc(c, e, B_CYCLONE, "cyclone (healer)"))
                    return true;
        // Starfall: enemies in reach and none of them in our breakable CC
        bool ccNear = false, enemyNear = false;
        for (Player* e : c.enemies)
        {
            if (Dist(bot, e) < 36.0f)
                enemyNear = true;
            if (InBreakableCc(e) && Dist(bot, e) < 40.0f)
                ccNear = true;
        }
        if (enemyNear && !ccNear && mk && bot->HasAura(mk) && Cast(c, bot, B_STARFALL, "starfall"))
            return true;
        if (mana < 30.0f && Cast(c, bot, B_INNERVATE, "innervate self"))
            return true;
        // remove curses / poisons on ourselves (form-free spells only when out of Moonkin is cheap: skip in form)
        return false;
    }

    bool BalanceRotation(Ctx& c, Unit* t, float mana, bool moving)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t))
            return false;
        uint32 mf = Rank(c, B_MOONFIRE), is = Rank(c, B_SWARM);
        if (is && !t->HasAura(is, bot->GetGUID()) && Cast(c, t, B_SWARM, "insect swarm"))
            return true;
        if (mf && !t->HasAura(mf, bot->GetGUID()) && Cast(c, t, B_MOONFIRE, "moonfire"))
            return true;
        if (!moving)
        {
            bool lunar = bot->HasAura(BA_LUNAR), solar = bot->HasAura(BA_SOLAR);
            uint32 nuke = lunar ? B_STARFIRE : B_WRATH;
            if (!lunar && !solar && Hp(t) > 30.0f && MageCastOk(c, CastMsOf(c, B_STARFIRE)))
                nuke = B_STARFIRE;
            if (LockCast(c, t, nuke, nuke == B_STARFIRE ? "starfire" : "wrath"))
                return true;
            if (nuke != B_WRATH && LockCast(c, t, B_WRATH, "wrath"))
                return true;
        }
        // the kite: Moonfire refresh / other enemies dotted
        for (Player* e : c.enemies)
            if (e != t && mf && !InBreakableCc(e) && !DamageImmune(e) && !e->HasAura(mf, bot->GetGUID()) &&
                Dist(bot, e) < 30.0f && Los(bot, e) && Cast(c, e, B_MOONFIRE, "moonfire (2nd)"))
                return true;
        if (moving && mana > 40.0f && Cast(c, t, B_MOONFIRE, "moonfire (kite)"))
            return true;
        return false;
    }

    RangedSpec const SPEC_DRUID_BALANCE = {&KIT_DRUID_BALANCE, &BalanceRotation, nullptr, &BalanceMaintain, nullptr};
}  // namespace BrainImpl
