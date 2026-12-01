/*
 * mod-bot-tactics - PvP brain: Destruction warlock = RANGED role + the warlock layer (SpecWarlockAffliction.h) + this
 * rotation. Immolate upkeep, Conflagrate, Chaos Bolt, Incinerate (Backlash = instant), Soul Fire with Decimation,
 * Shadowburn execute, Shadowfury on a melee (layer), Corruption / curse on the move. Shadow Bolt is the fake cast.
 */

namespace BrainImpl
{
    Kit MakeWarlockDestroKit()
    {
        Kit k = MakeWarlockKit();
        k.ccLongGround = L_SFURY;
        return k;
    }
    Kit const KIT_WARLOCK_DESTRO = MakeWarlockDestroKit();
    LockFlavor const FLAVOR_DESTRO = {SPELL_SCHOOL_MASK_FIRE, L_SB};

    // mv22 (Destro vs Shadow priest: the priest dispels every Corruption, the brain re-dots and ends the duel at 1% mana
    // with one Life Tap; the old AI drank 0.7 mana potions per duel): a mana potion (off-GCD, own item cooldown) below
    // 30% mana, Life Tap below 25% while we still have the health for it.
    std::unordered_map<uint64, uint32> g_lockManaTry;
    std::mutex g_lockManaLock;

    bool LockManaPotion(Ctx& c)
    {
        Player* bot = c.bot;
        if (bot->duel && Pm(c, PRM_CORE_NO_DUEL_POTIONS) > 0.5f)  // hotfix 2026-11-18: no mana potion in a duel
            return false;
        {
            std::lock_guard<std::mutex> lock(g_lockManaLock);
            uint32& last = g_lockManaTry[bot->GetGUID().GetRawValue()];
            if (c.now - last < 2000)
                return false;
            last = c.now;
        }
        for (uint8 bag = INVENTORY_SLOT_BAG_START; bag <= INVENTORY_SLOT_ITEM_END; ++bag)
        {
            std::vector<Item*> items;
            if (bag >= INVENTORY_SLOT_ITEM_START && bag < INVENTORY_SLOT_ITEM_END)
            {
                if (Item* it = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, bag))
                    items.push_back(it);
            }
            else if (bag < INVENTORY_SLOT_BAG_END)
            {
                if (Bag* b = bot->GetBagByPos(bag))
                    for (uint32 i = 0; i < b->GetBagSize(); ++i)
                        if (Item* it = b->GetItemByPos(i))
                            items.push_back(it);
            }
            for (Item* it : items)
            {
                ItemTemplate const* p = it->GetTemplate();
                if (p->Class != ITEM_CLASS_CONSUMABLE || p->RequiredLevel > bot->GetLevel())
                    continue;
                for (uint8 i = 0; i < MAX_ITEM_PROTO_SPELLS; ++i)
                {
                    if (p->Spells[i].SpellId <= 0 || p->Spells[i].SpellTrigger != ITEM_SPELLTRIGGER_ON_USE)
                        continue;
                    SpellInfo const* si = sSpellMgr->GetSpellInfo(p->Spells[i].SpellId);
                    if (!si || !si->HasEffect(SPELL_EFFECT_ENERGIZE) || si->GetEffect(EFFECT_0).MiscValue != POWER_MANA)
                        continue;
                    if (bot->HasSpellCooldown(si->Id))
                        return false;
                    if (bot->CastSpell(bot, si->Id, false, it) == SPELL_CAST_OK)
                    {
                        Act(c, "mana potion");
                        return true;
                    }
                    return false;
                }
            }
        }
        return false;
    }

    bool DestroRotation(Ctx& c, Unit* t, float mana, bool moving);

    // fear window: Corruption and the curse; Immolate when its hit leaves the fear standing and there is still time for
    // the Chaos Bolt after it (Conflagrate follows once the fear is over)
    bool LockImmolateInFear(Ctx& c, Unit* t, FearWin const& w)
    {
        uint32 immo = Rank(c, L_IMMO);
        return immo && !t->HasAura(immo, c.bot->GetGUID()) && LockEstHit(c, t, L_IMMO) < float(w.budget) * 0.6f &&
               w.endMs > int32(CastMsOf(c, L_IMMO) + CastMsOf(c, L_CHAOS)) + 500 &&
               LockCast(c, t, L_IMMO, "immolate (fear window)");
    }

    bool DestroFearSetup(Ctx& c, Unit* t, FearWin const& w)
    {
        if (LockDots(c, t, true, L_COE, "curse of the elements (fear window)"))
            return true;
        return LockImmolateInFear(c, t, w);
    }

    LockFearPlan const PLAN_DESTRO = {&DestroFearSetup, {L_CHAOS, L_INCIN}, &DestroRotation};

    bool DestroMaintain(Ctx& c, Player* tgt, Player* onMe, float mana)
    {
        if (LockReflexes(c, tgt, onMe, mana, FLAVOR_DESTRO))
            return true;
        if (mana < 30.0f)
            LockManaPotion(c);  // off-GCD
        if (mana < 25.0f && Hp(c.bot) > 45.0f && !onMe && Cast(c, c.bot, L_LIFETAP, "life tap (low mana)"))
            return true;
        // warlock.sfury_go (LSD_PREP.md, Fable 2026-12-01: Shadowfury was only ever a defensive stun, the burst comp had no
        // go): the kill target low or its healer locked -> Shadowfury on it; the stun window below then casts into it.
        // Not onto one of our breakable CCs (Fear / Hex / Seduction within its 8 yd).
        if (float const goHp = Pm(c, PRM_WARLOCK_SFURY_GO); goHp > 0.0f && tgt && !onMe && !Casting(c.bot) &&
            !Controlled(tgt) && !InBreakableCc(tgt) && !DamageImmune(tgt) && Dist(c.bot, tgt) <= 30.0f &&
            Los(c.bot, tgt) && BtPvp::DrAllows(tgt, Rank(c, L_SFURY)))
        {
            bool healerFree = false, ccNear = false;
            for (Player* e : c.enemies)
            {
                if (e != tgt && IsHealerP(e) && e->IsAlive() && !Controlled(e) && Dist(e, tgt) <= 40.0f)
                    healerFree = true;
                if (e != tgt && InBreakableCc(e) && Dist(e, tgt) <= 9.0f)
                    ccNear = true;
            }
            if (!ccNear && (Hp(tgt) < goHp || !healerFree) && CastAt(c, tgt, L_SFURY, "shadowfury (go)"))
                return true;
        }
        // warlock.r1 LR_STUNWIN: the target is stunned (our Shadowfury, a partner's stun) - stand and cast into it: Immolate,
        // Conflagrate, Chaos Bolt / Incinerate when they fit. Before: `18023 shadowfury` -> "move out of dead zone" for the
        // whole 3 s, snared, 2.9 yd won, 0 casts (bench duel_warlock2p_vs_rogue0p_m816_20261118_035609_r8_L4).
        if (int32 const stunLeft = LockStunWindow(c, tgt, onMe))
        {
            Player* bot = c.bot;
            if (MovingNow(bot) && c.s->moving)
                StopMove(c);
            if (!Casting(bot))
            {
                g_lockStunWinMs = stunLeft + 600;
                bool const went = DestroRotation(c, tgt, mana, false);
                g_lockStunWinMs = 0;
                if (went)
                    LockOf(c).stunCastMs = c.now;
            }
            return true;
        }
        // warlock.fable_variant 4096 (Destruction turret, SpecWarlockAffliction.h LockTurret): a free melee on us that we
        // cannot leave and no kick ready - stand and cast instead of running with Conflagrate / the DoTs only
        if (tgt && onMe && !LockNoHit(c, tgt) && !DamageImmune(tgt) && LockTurret(c))
        {
            Player* bot = c.bot;
            if (MovingNow(bot) && c.s->moving)
                StopMove(c);
            if (!Casting(bot))
            {
                // warlock.r1 LR_KICK: its kick is ready and no fake cast was shown - the Shadow Bolt fake cast first (the
                // instants until it can go out), then the fire casts are free for 9 s
                bool const baitFirst = LockR1(c, LR_KICK) && KickThreat(c, 1700) && !LockKickFree(c);
                if (!baitFirst || !LockKickBait(c, tgt, FLAVOR_DESTRO.baitSpell))
                {
                    g_castUnderMelee = true;
                    DestroRotation(c, tgt, mana, baitFirst);
                    g_castUnderMelee = false;
                }
            }
            return true;
        }
        FearWin w;
        return LockFearWindowOf(c, tgt, w) && LockFearWindow(c, w, mana, PLAN_DESTRO);
    }

    bool DestroRotation(Ctx& c, Unit* t, float mana, bool moving)
    {
        Player* bot = c.bot;
        if (!t || LockNoHit(c, t) || DamageImmune(t))
            return false;
        float th = Hp(t);
        if (th < 20.0f && Cast(c, t, L_SBURN, "shadowburn (execute)"))
            return true;
        uint32 immo = Rank(c, L_IMMO);
        bool immoUp = immo && t->HasAura(immo, bot->GetGUID());
        if (immoUp && Cast(c, t, L_CONFLAG, "conflagrate"))
            return true;
        // Backlash: instant Incinerate / Shadow Bolt
        if (bot->HasAura(LA_BACKLASH))
        {
            uint32 inst = Rank(c, L_INCIN) ? L_INCIN : L_SB;
            if (InstantNow(c, inst) && Cast(c, t, inst, "backlash bolt"))
                return true;
        }
        // mv21 (old Destro vs Shadow priest 9-23, brain 1-31: the brain never used Corruption / curse / Death Coil and
        // drained 5x per duel): Death Coil as heal + horror when we drop, the instant DoTs before the cast block
        // (LR_STUNWIN: inside a stun on the target no Death Coil - its horror would be wasted - and the casts before the
        // instant DoTs: Immolate lands in the stun, Conflagrate follows)
        bool const stunWin = g_lockStunWinMs > 0;
        if (!stunWin && Hp(bot) < 55.0f && !PhysImmune(t) && Cast(c, t, L_COIL, "death coil (heal)"))
            return true;
        if (!stunWin && LockDots(c, t, true, L_COE, "curse of the elements"))
            return true;
        if (!moving)
        {
            if (!immoUp && LockCast(c, t, L_IMMO, "immolate"))
                return true;
            if (LockCast(c, t, L_CHAOS, "chaos bolt"))
                return true;
            if (bot->HasAura(LA_DECIMATION) && LockCast(c, t, L_SOULFIRE, "soul fire (decimation)"))
                return true;
            if (LockCast(c, t, Rank(c, L_INCIN) ? L_INCIN : L_SB, "incinerate"))
                return true;
            if (!MageCastOk(c, CastMsOf(c, L_INCIN)) && LockBait(c, t, FLAVOR_DESTRO.baitSpell))
                return true;
        }
        if (LockDots(c, t, true, L_COE, "curse of the elements"))
            return true;
        if (mana < 60.0f && Hp(bot) > 70.0f && Cast(c, bot, L_LIFETAP, "life tap (moving)"))
            return true;
        return false;
    }

    RangedSpec const SPEC_WARLOCK_DESTRO = {&KIT_WARLOCK_DESTRO, &DestroRotation, nullptr, &DestroMaintain, nullptr, nullptr,
                                            &LockKeepCcCast};
}  // namespace BrainImpl
