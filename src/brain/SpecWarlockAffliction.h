/*
 * mod-bot-tactics - PvP brain: warlock = RANGED role + KIT_WARLOCK_* + these hooks. This file holds the warlock layer
 * shared by the three trees (cast hold / fake cast, Howl of Terror, Fear with DR, Death Coil, Shadowfury, felhunter
 * Spell Lock / Devour Magic, Demonic Circle, Life Tap, healthstone, Drain Life, armor) and the Affliction rotation.
 * SpecWarlockDestruction.h / SpecWarlockDemonology.h add their rotations on top. The cast gate is the mage's
 * (MageCastOk / MeleeEta in SpecMageFrost.h): a cast starts only when it can finish.
 */

namespace BrainImpl
{
    enum : uint32
    {
        L_SB = 686, L_CORR = 172, L_COA = 980, L_COE = 1490, L_COEX = 18223, L_COT = 1714, L_UA = 30108,
        L_HAUNT = 48181, L_IMMO = 348, L_CONFLAG = 17962, L_CHAOS = 50796, L_INCIN = 29722, L_SOULFIRE = 6353,
        L_FEAR = 5782, L_HOWL = 5484, L_COIL = 6789, L_SFURY = 30283, L_LIFETAP = 1454, L_DRAINLIFE = 689,
        L_SBURN = 17877, L_FELARMOR = 28176, L_DEMONARMOR = 706, L_DCSUM = 48018, L_DCTP = 48020, L_META = 47241,
        L_IMMOAURA = 50589, L_DCHARGE = 54785, L_HSCREATE = 6201, L_SPELLLOCK = 19244, L_DEVOUR = 19505,
        L_SEARING = 5676, L_DEMEMP = 47193, L_SHADOWCLEAVE = 50581,
        // auras
        LA_NIGHTFALL = 17941, LA_BACKLASH = 34936, LA_DECIMATION = 63167, LA_MOLTENCORE = 71165,
        LA_BACKDRAFT = 54277, LA_DCIRCLE = 62388
    };

    Kit MakeWarlockKit()
    {
        Kit k;
        k.ccHealer[0] = L_FEAR;
        k.ccShort = L_COIL;
        k.slowRanged = L_COEX;
        return k;
    }

    struct LockMem
    {
        uint32 baitMs = 0;
        uint32 fearMs = 0;
        uint32 petMs = 0;
        uint32 tapMs = 0;
        // DoT re-apply limit vs a dispeller: when our last Corruption went on (and on whom); one gone within 8 s was
        // dispelled -> no second one before corrDispelMs + 8 s
        uint32 corrMs = 0;
        uint64 corrTgt = 0;
        uint32 corrDispelMs = 0;
    };
    std::mutex g_lockLock;
    std::unordered_map<uint64, LockMem> g_lockMem;

    LockMem& LockOf(Ctx& c)
    {
        std::lock_guard<std::mutex> lock(g_lockLock);
        return g_lockMem[c.bot->GetGUID().GetRawValue()];
    }

    // our curse on t (one curse per warlock and target)
    bool HasOurCurse(Ctx& c, Unit* t)
    {
        for (uint32 cu : {L_COA, L_COE, L_COEX, L_COT})
            if (uint32 id = Rank(c, cu))
                if (t->HasAura(id, c.bot->GetGUID()))
                    return true;
        return false;
    }

    // Dots shared by the trees: Corruption, the curse (Exhaustion on a free melee, Elements / Agony otherwise).
    // Instants: usable on the move.
    bool LockDots(Ctx& c, Unit* t, bool corruption, uint32 curse, char const* tag)
    {
        Player* bot = c.bot;
        if (corruption && Rank(c, L_CORR) && !t->HasAura(Rank(c, L_CORR), bot->GetGUID()))
        {
            // mv22 Destro vs Shadow priest: the priest dispelled every Corruption (8 per duel) and the warlock re-dotted
            // into it until out of mana. Ours gone within 8 s of the cast = dispelled: no re-dot for 8 s, the fire /
            // shadow casts go first.
            LockMem& lm = LockOf(c);
            uint64 tg = t->GetGUID().GetRawValue();
            if (lm.corrTgt == tg && lm.corrMs && c.now - lm.corrMs < 8000 && c.now - lm.corrMs > 1500)
            {
                lm.corrDispelMs = c.now;
                lm.corrMs = 0;
            }
            // (not for Affliction: Unstable Affliction punishes the dispel and its damage is the DoTs - casters47 Aff vs Shadow
            // priest: 63 Corruptions per 32 rounds, old 124, 13-19 vs old 17-15)
            bool hold = !Rank(c, L_UA) && lm.corrTgt == tg && lm.corrDispelMs && c.now - lm.corrDispelMs < 8000;
            if (!hold && Cast(c, t, L_CORR, "corruption"))
            {
                lm.corrMs = c.now;
                lm.corrTgt = tg;
                return true;
            }
        }
        if (!HasOurCurse(c, t))
        {
            Player* tp = t->ToPlayer();
            if (tp && IsMeleeP(tp) && Rank(c, L_COEX) && !t->HasAura(A_HOF) && Cast(c, t, L_COEX, "curse of exhaustion"))
                return true;
            if (Cast(c, t, curse, tag))
                return true;
        }
        return false;
    }

    struct LockFlavor
    {
        uint32 mainSchool;  // a kick there costs us
        uint32 baitSpell;   // fake cast of the other school
    };

    // ------------------------------------------------------------------------------------------------
    // Pet by matchup (owner request 2026-11-13): Succubus vs a melee (Seduction peel), Felhunter vs casters / healers
    // (Spell Lock, Devour Magic). Swapped only out of combat when the opponent is known in advance (bench prep, arena
    // preparation, a duel before it starts); otherwise the default Felhunter stays. Demonology keeps its Felguard.
    // BotTactics.Brain.WarlockMatchupPet (default 1).
    // ------------------------------------------------------------------------------------------------
    std::atomic<bool> g_lockMatchPet{true};
    enum : uint32
    {
        L_SUM_FELHUNTER = 691, L_SUM_SUCCUBUS = 712, L_FELDOM = 18708, L_SEDUCTION = 6358,
        PET_FELHUNTER = 417, PET_SUCCUBUS = 1863, PET_FELGUARD = 17252
    };

    // instant = bench prep (triggered summon, like the bench's hunter pet restore); otherwise a real cast, with Fel
    // Domination first when it is ready. true = a summon went out / was started.
    bool LockMatchupPet(Player* bot, std::vector<Player*> const& opponents, bool instant)
    {
        if (!g_lockMatchPet.load(std::memory_order_relaxed) || bot->getClass() != CLASS_WARLOCK || opponents.empty() ||
            bot->IsInCombat() || !bot->IsAlive() || bot->IsMounted() || AiFactory::GetPlayerSpecTab(bot) == 1)
            return false;
        bool melee = false;
        for (Player* o : opponents)
            if (o && IsMeleeP(o))
                melee = true;
        uint32 summon = melee ? L_SUM_SUCCUBUS : L_SUM_FELHUNTER;
        uint32 entry = melee ? PET_SUCCUBUS : PET_FELHUNTER;
        if (!bot->HasSpell(summon))
            return false;
        Pet* pet = bot->GetPet();
        if (pet && pet->IsAlive() && pet->GetEntry() == entry)
            return false;
        if (instant)
            return bot->CastSpell(bot, summon, true) == SPELL_CAST_OK;
        if (bot->GetCurrentSpell(CURRENT_GENERIC_SPELL) || bot->isMoving())
            return false;
        if (bot->HasSpell(L_FELDOM) && !bot->HasSpellCooldown(L_FELDOM) && !bot->HasAura(L_FELDOM))
            bot->CastSpell(bot, L_FELDOM, false);
        return bot->CastSpell(bot, summon, false) == SPELL_CAST_OK;
    }

    // Felhunter: Spell Lock a heal / CC / long cast in its reach, Devour Magic a CC off a teammate or a buff off an enemy
    // Succubus: Seduction on a melee on us (peel), never on a target our DoTs would break it on, fear DR checked
    void LockPet(Ctx& c)
    {
        Player* bot = c.bot;
        Pet* pet = bot->GetPet();
        LockMem& lm = LockOf(c);
        if (!pet || !pet->IsAlive() || c.now - lm.petMs < 500)
            return;
        if (pet->GetEntry() == PET_SUCCUBUS)
        {
            uint32 sed = 0;
            for (uint32 id : {6358u})
                if (pet->HasSpell(id))
                    sed = id;
            if (!sed || pet->HasSpellCooldown(sed) || pet->GetCurrentSpell(CURRENT_GENERIC_SPELL))
                return;
            for (Player* e : c.enemies)
            {
                if (!IsMeleeP(e) || Dist(e, bot) > 8.0f || Controlled(e) || InBreakableCc(e) || FearImmune(e) ||
                    BtPvp::HasDamageOverTime(e) || !BtPvp::DrAllows(e, sed) || pet->GetDistance(e) > 28.0f ||
                    !pet->IsWithinLOSInMap(e))
                    continue;
                if (pet->CastSpell(e, sed, false) == SPELL_CAST_OK)
                {
                    lm.petMs = c.now;
                    Act(c, "seduction (succubus peel)");
                    return;
                }
            }
            return;
        }
        uint32 lockId = pet->HasSpell(19647) ? 19647 : (pet->HasSpell(L_SPELLLOCK) ? L_SPELLLOCK : 0);
        if (lockId && !pet->HasSpellCooldown(lockId))
            for (Player* e : c.enemies)
            {
                Spell* sp = e->GetCurrentSpell(CURRENT_GENERIC_SPELL);
                if (!sp)
                    sp = e->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
                if (!sp)
                    continue;
                SpellInfo const* esi = sp->GetSpellInfo();
                bool channel = esi->IsChanneled();
                if (!channel && (sp->GetCastTime() < 1000 || sp->GetCastTimeRemaining() < 200))
                    continue;
                // in a duel any cast of a caster (a heal, Mind Blast, Vampiric Touch: the school lockout stops it - the old
                // warlock Spell Locked a Shadow priest 2.5x per round, the brain 1.2x, 18-14 vs 19-13)
                bool duelCaster = c.enemies.size() == 1 && !IsMeleeP(e) && e->getClass() != CLASS_HUNTER;
                if (!IsHealerP(e) && !duelCaster && !esi->IsPositive() && !BtPvp::IsCcSpell(esi) && sp->GetCastTime() < 1800 && !channel)
                    continue;
                if (pet->GetDistance(e) > 29.0f || !pet->IsWithinLOSInMap(e))
                    continue;
                if (pet->CastSpell(e, lockId, false) == SPELL_CAST_OK)
                {
                    lm.petMs = c.now;
                    Act(c, "spell lock (felhunter)");
                    return;
                }
            }
        uint32 dev = 0;
        for (uint32 id : {48011u, 27277u, 27276u, 19736u, 19731u, 19505u})
            if (pet->HasSpell(id))
            {
                dev = id;
                break;
            }
        if (!dev || pet->HasSpellCooldown(dev))
            return;
        for (Player* a : c.allies)
            if (a != bot && DispelUseful(a, true) && pet->GetDistance(a) < 29.0f && pet->CastSpell(a, dev, false) == SPELL_CAST_OK)
            {
                lm.petMs = c.now;
                Act(c, "devour magic (teammate cc)");
                return;
            }
        // the felhunter devours for free: also a magic absorb shield (PW:Shield, Ice Barrier, Mana Shield, Sacred Shield) - the
        // old warlock devoured ~6x per duel vs a Shadow priest (10-6), the brain only worth-it buffs (casters40: 2-14)
        auto absorbUp = [](Player* e) {
            for (auto const& kv : e->GetAppliedAuras())
            {
                SpellInfo const* si = kv.second->GetBase()->GetSpellInfo();
                if (kv.second->IsPositive() && si->Dispel == DISPEL_MAGIC && si->HasAura(SPELL_AURA_SCHOOL_ABSORB))
                    return true;
            }
            return false;
        };
        for (Player* e : c.enemies)
            if ((StealWorth(e) || absorbUp(e)) && pet->GetDistance(e) < 29.0f && pet->IsWithinLOSInMap(e) &&
                pet->CastSpell(e, dev, false) == SPELL_CAST_OK)
            {
                lm.petMs = c.now;
                Act(c, "devour magic (enemy buff)");
                return;
            }
    }

    // Shared warlock reflexes (Maintain hook). true = done for this tick.
    bool LockReflexes(Ctx& c, Player* tgt, Player* onMe, float mana, LockFlavor const& fl)
    {
        Player* bot = c.bot;
        LockMem& lm = LockOf(c);
        float hp = Hp(bot);
        int attackers = 0;
        for (Player* e : c.enemies)
            if (!Controlled(e) && (e->GetVictim() == bot || (e->GetTarget() == bot->GetGUID() && !IsMeleeP(e))))
                ++attackers;
        bool attacked = attackers > 0 || onMe;
        LockPet(c);

        // cast in flight: hold it while it lands before the melee / an interrupt; cancel otherwise (bait school stays)
        if (Spell* cs = CastingNow(bot))
        {
            int32 left = cs->GetCastTimeRemaining();
            bool bait = cs->GetSpellInfo()->GetSchoolMask() != fl.mainSchool && !BtPvp::IsCcSpell(cs->GetSpellInfo());
            if (!bait && left > 200 && KickThreat(c, uint32(left)))
            {
                bot->InterruptSpell(CURRENT_GENERIC_SPELL);
                Act(c, "cancel cast (interrupt threat)");
            }
            else if (Rooted(bot) || BtPvp::IsCcSpell(cs->GetSpellInfo()) || MeleeEta(c) > float(left) / 1000.0f)
                return true;
            else
            {
                // the melee arrives first: drop it now so Howl / Death Coil / the kite can go out this tick
                bot->InterruptSpell(CURRENT_GENERIC_SPELL);
                Act(c, "cancel cast (melee arrives)");
            }
        }
        if (bot->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
        {
            // Drain Life / Drain Soul: through a melee only when we are rooted anyway; an interrupt in reach ends it
            // a kick in reach ends it (KickThreat: <= 10 yd, the kicker has the mana; a ranged silence only locks a school)
            if (KickThreat(c, 600) || (MeleeEta(c) < 0.6f && !Rooted(bot)))
            {
                bot->InterruptSpell(CURRENT_CHANNELED_SPELL);
                Act(c, "cancel channel (threat)");
            }
            else
                return true;
        }

        RacialSustain(c, attacked);

        // Demonic Circle: placed early in the fight (no enemy close), teleport when a melee sticks to us snared / rooted
        uint32 dcs = Rank(c, L_DCSUM);
        if (dcs && !bot->HasAura(LA_DCIRCLE) && !onMe && MeleeEta(c) > 3.0f && Cast(c, bot, L_DCSUM, "demonic circle: summon"))
            return true;
        if (onMe && bot->HasAura(LA_DCIRCLE) && (Rooted(bot) || Slowed(bot) || hp < 50.0f) && Dist(bot, onMe) <= 6.0f &&
            Cast(c, bot, L_DCTP, "demonic circle: teleport", true))
        {
            c.s->kiteUntil = c.now + 1500;
            return true;
        }

        // Howl of Terror: free melee next to us (fear DR, not fear-immune); instant with the talent, else castable rooted
        int howlN = 0;
        for (Player* e : c.enemies)
            if (IsMeleeP(e) && !Controlled(e) && !FearImmune(e) && !InBreakableCc(e) && Dist(bot, e) <= 9.0f &&
                BtPvp::DrAllows(e, Rank(c, L_HOWL)))
                ++howlN;
        if (howlN && (InstantNow(c, L_HOWL) || MageCastOk(c, CastMsOf(c, L_HOWL))) && Cast(c, bot, L_HOWL, "howl of terror"))
        {
            lm.fearMs = c.now;
            return true;
        }
        // Shadowfury (Destruction): stun a free melee arriving / on us
        if (onMe && !Controlled(onMe) && BtPvp::DrAllows(onMe, Rank(c, L_SFURY)) && CastAt(c, onMe, L_SFURY, "shadowfury"))
            return true;
        // Death Coil on a caster in a duel when we are hurt: a 3 s horror stops its casts and heals us (the old warlock
        // coiled the Shadow priest ~1x per round)
        // Howl of Terror on a caster in our face (a Shadow priest after its Scream / a mage after Blink in)
        for (Player* e : c.enemies)
            if (!IsMeleeP(e) && Dist(bot, e) <= 9.0f && !Controlled(e) && !InBreakableCc(e) && !FearImmune(e) && hp < 70.0f &&
                BtPvp::DrAllows(e, Rank(c, L_HOWL)) && Cast(c, bot, L_HOWL, "howl of terror (caster in reach)"))
                return true;
        if (!onMe && hp < 55.0f && c.enemies.size() == 1 && !IsMeleeP(c.enemies[0]) && !Controlled(c.enemies[0]) &&
            !InBreakableCc(c.enemies[0]) && BtPvp::DrAllows(c.enemies[0], Rank(c, L_COIL)) &&
            Cast(c, c.enemies[0], L_COIL, "death coil (caster)"))
            return true;
        // Death Coil: melee on us and we are hurt (horror + heal), or our healer's melee
        if (onMe && hp < 70.0f && !Controlled(onMe) && !InBreakableCc(onMe) && BtPvp::DrAllows(onMe, Rank(c, L_COIL)) &&
            Cast(c, onMe, L_COIL, "death coil (self-peel)"))
            return true;
        // Fear the melee on us (cast: only when it lands) - it is the reset of the kite
        if (onMe && !FearImmune(onMe) && !Controlled(onMe) && !InBreakableCc(onMe) && c.now - lm.fearMs > 2000 &&
            BtPvp::DrAllows(onMe, Rank(c, L_FEAR)) && !InterruptThreat(c, CastMsOf(c, L_FEAR) + 200) &&
            (Rooted(onMe) || Hp(onMe) > 20.0f) && Cast(c, onMe, L_FEAR, "fear (melee on us)"))
        {
            lm.fearMs = c.now;
            return true;
        }
        // Fear the enemy healer in a team fight while the kill target is low
        if (c.enemies.size() >= 2 && tgt && Hp(tgt) < 50.0f && c.now - lm.fearMs > 2000)
            for (Player* e : c.enemies)
                if (e != tgt && IsHealerP(e) && !FearImmune(e) && !InBreakableCc(e) && BtPvp::DrAllows(e, Rank(c, L_FEAR)) &&
                    MageCastOk(c, CastMsOf(c, L_FEAR)) && Cast(c, e, L_FEAR, "fear healer (kill window)"))
                {
                    lm.fearMs = c.now;
                    return true;
                }

        // Life Tap: mana low and health to spare (not right under a melee unless very low on mana)
        if (mana < 30.0f && hp > 55.0f && (!onMe || mana < 10.0f) && Cast(c, bot, L_LIFETAP, "life tap"))
            return true;
        // healthstone: make one when we have none and nothing is near (3 s cast)
        if (!onMe && MeleeEta(c) > 6.0f && !InterruptThreat(c, 3500) && hp > 50.0f && c.now - lm.tapMs > 20000 &&
            !FindHealItem(bot) && Rank(c, L_HSCREATE))
        {
            lm.tapMs = c.now;
            if (Cast(c, bot, L_HSCREATE, "create healthstone"))
                return true;
        }
        // Drain Life when low and nothing reaches us - with our Corruption ticking (casters35 Affliction vs Shadow priest: 11
        // Drain Lifes per duel and 2 Corruptions, the DoTs fell off while we channelled - 0-16 vs old 10-6)
        if (hp < 45.0f && tgt && (hp < 30.0f || !Rank(c, L_CORR) || tgt->HasAura(Rank(c, L_CORR), bot->GetGUID())) && !InBreakableCc(tgt) && !DamageImmune(tgt) && MageCastOk(c, 3000) && Cast(c, tgt, L_DRAINLIFE, "drain life"))
            return true;
        // armor
        uint32 fa = Rank(c, L_FELARMOR), da = Rank(c, L_DEMONARMOR);
        if (!onMe && !(fa && bot->HasAura(fa)) && !(da && bot->HasAura(da)) &&
            (Cast(c, bot, L_FELARMOR, "fel armor") || Cast(c, bot, L_DEMONARMOR, "demon armor")))
            return true;
        return false;
    }

    // fake cast of the other school while an interrupt is ready in reach
    bool LockBait(Ctx& c, Unit* t, uint32 bait)
    {
        LockMem& lm = LockOf(c);
        if (c.now - lm.baitMs < 5000 || !InterruptThreat(c, 1500) || MeleeEta(c) < 1.5f)
            return false;
        if (Cast(c, t, bait, "bait cast (fake cast)"))
        {
            lm.baitMs = c.now;
            return true;
        }
        return false;
    }

    // a cast-time spell when it can finish (walks into range first)
    bool LockCast(Ctx& c, Unit* t, uint32 first, char const* what)
    {
        if (!Rank(c, first) || !Ready(c, Rank(c, first)) || !MageCastOk(c, CastMsOf(c, first)))
            return false;
        if (MageToRange(c, t, first))
            return true;
        return Cast(c, t, first, what);
    }

    // ------------------------------------------------------------------------------------------------
    // Affliction
    // ------------------------------------------------------------------------------------------------
    Kit const KIT_WARLOCK_AFF = MakeWarlockKit();
    LockFlavor const FLAVOR_AFF = {SPELL_SCHOOL_MASK_SHADOW, L_IMMO};

    bool AffMaintain(Ctx& c, Player* tgt, Player* onMe, float mana) { return LockReflexes(c, tgt, onMe, mana, FLAVOR_AFF); }

    bool AffRotation(Ctx& c, Unit* t, float mana, bool moving)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t))
            return false;
        // Nightfall: instant Shadow Bolt
        if (bot->HasAura(LA_NIGHTFALL) && InstantNow(c, L_SB) && Cast(c, t, L_SB, "shadow bolt (nightfall)"))
            return true;
        if (LockDots(c, t, true, L_COA, "curse of agony"))
            return true;
        if (!moving)
        {
            // Unstable Affliction (dispel deterrent) and Haunt first, then Shadow Bolt
            uint32 ua = Rank(c, L_UA);
            if (ua && !t->HasAura(ua, bot->GetGUID()) && LockCast(c, t, L_UA, "unstable affliction"))
                return true;
            if (LockCast(c, t, L_HAUNT, "haunt"))
                return true;
            // the other enemies get Corruption / UA too while the target is dotted (team fights)
            for (Player* e : c.enemies)
                if (e != t && !InBreakableCc(e) && !DamageImmune(e) && Dist(bot, e) < 35.0f && Los(bot, e) &&
                    !(c.co->ccPending == e->GetGUID() && c.now - c.co->ccPendingMs < 1500) && LockDots(c, e, true, L_COA, "curse of agony (2nd)"))
                    return true;
            if (Hp(bot) < 70.0f && (Hp(bot) < 30.0f || !Rank(c, L_CORR) || t->HasAura(Rank(c, L_CORR), bot->GetGUID())) && LockCast(c, t, L_DRAINLIFE, "drain life"))
                return true;
            if (LockCast(c, t, L_SB, "shadow bolt"))
                return true;
            if (!MageCastOk(c, CastMsOf(c, L_SB)) && LockBait(c, t, FLAVOR_AFF.baitSpell))
                return true;
        }
        // nothing to do on the move: dot the other enemies
        for (Player* e : c.enemies)
            if (e != t && !InBreakableCc(e) && !DamageImmune(e) && Dist(bot, e) < 35.0f && Los(bot, e) &&
                LockDots(c, e, true, L_COA, "curse of agony (2nd)"))
                return true;
        if (mana < 60.0f && Hp(bot) > 70.0f && Cast(c, bot, L_LIFETAP, "life tap (moving)"))
            return true;
        return false;
    }

    RangedSpec const SPEC_WARLOCK_AFF = {&KIT_WARLOCK_AFF, &AffRotation, nullptr, &AffMaintain, nullptr};
}  // namespace BrainImpl
