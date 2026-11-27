/*
 * mod-bot-tactics - PvP brain: rogue (Assassination / Combat / Subtlety) = MELEE role + KIT_ROGUE + these hooks.
 *
 *   stealth     out of combat with an enemy in sight: Stealth, approach (Sprint / Shadowstep when far), Sap a second
 *               enemy (2v2 healer) that is out of combat, Premeditation, then the opener: Cheap Shot (opening stun DR
 *               free), else Garrote (caster, behind) / Ambush (dagger, behind); Vanish re-enters this phase
 *   stun lock   Kidney Shot as the Cheap Shot / another stun runs out (< 0.4 s left), with 4+ combo points (3 to stop a
 *               cast, 2 in the kill window), only when its DR allows; energy is pooled for it while the stun runs
 *   control     Kick (role layer), Kidney / Gouge on a cast when Kick is down, Blind as a reset when we are losing
 *               (never on a DoT'd target) and on the enemy healer in the kill window, Dismantle vs weapon classes
 *   defensives  Cloak of Shadows (role layer vs casts at us; here also vs magic roots / DoTs when low), Evasion vs
 *               physical attackers, Vanish when low (back into the opener), Preparation when Vanish + Evasion are down
 *   economy     Slice and Dice upkeep (Combat / Assassination), Rupture for Hunger for Blood, Envenom with Deadly
 *               Poison on the target, Eviscerate otherwise; finishers at 5 points or to kill; Cold Blood first in the
 *               kill window; burst: Adrenaline Rush (low energy), Blade Flurry, Killing Spree, Shadow Dance
 * Talent spells are checked with HasSpell (Rank() = 0 when unknown), so one table serves all three trees.
 */

namespace BrainImpl
{
    enum : uint32
    {
        RG_STEALTH = 1784, RG_SS = 1752, RG_BACKSTAB = 53, RG_EVISC = 2098, RG_SND = 5171, RG_RUPTURE = 1943,
        RG_KIDNEY = 408, RG_CHEAP = 1833, RG_GARROTE = 703, RG_AMBUSH = 8676, RG_GOUGE = 1776, RG_BLIND = 2094,
        RG_SAP = 6770, RG_KICK = 1766, RG_EVASION = 5277, RG_CLOAK = 31224, RG_VANISH = 1856, RG_SPRINT = 2983,
        RG_SHADOWSTEP = 36554, RG_PREP = 14185, RG_DISMANTLE = 51722, RG_HEMO = 16511, RG_MUTILATE = 1329,
        RG_ENVENOM = 32645, RG_COLDBLOOD = 14177, RG_ADRENALINE = 13750, RG_FLURRY = 13877, RG_SPREE = 51690,
        RG_DANCE = 51713, RG_PREMED = 14183, RG_DEADLYTHROW = 26679, RG_HFB = 51662, RG_HFB_BUFF = 63848,
        RG_RIPOSTE = 14251, RG_GHOSTLY = 14278
    };

    // Deadly Poison debuff, all ranks (Envenom consumes it)
    uint32 const RG_DEADLY_AURAS[] = {2818, 2819, 11353, 11354, 25349, 26968, 27187, 57969, 57970};
    std::mutex g_rgLock;  // per-bot rogue maps below (map update threads)

    Kit MakeRogueKit()
    {
        Kit k;
        k.interrupt[0] = RG_KICK;
        k.ccShort = RG_GOUGE;           // peel: Gouge the melee on our healer
        k.gapCloser[0] = RG_SHADOWSTEP;
        k.antiMagic = RG_CLOAK;
        k.disarm = RG_DISMANTLE;
        return k;
    }
    Kit const KIT_ROGUE = MakeRogueKit();

    // rogue.fable (Rogue R1, FABLE_ROGUE_R1.md; default 0 = behaviour unchanged). Per tree: rogue:0/rogue.fable=63
    enum : uint32
    {
        RGF_POISON_ONE = 1,     // one poison imbue per call: the second no longer cancels the first (Assa: Deadly lands)
        RGF_KIDNEY_ENERGY = 2,  // no strike inside the opener stun that leaves less than the Kidney energy at its end
        RGF_ROOT_CLOAK = 4,     // magic root / held snare vs a kiter: Cloak of Shadows (waits out the GCD), no medallion
        RGF_EVASION_EARLY = 8,  // 1v1: Evasion below 85% under a free physical attacker (not at 60%)
        RGF_COLD_BLOOD = 16,    // Cold Blood only together with the Envenom / Eviscerate it is meant for
        RGF_IMMUNE_WAIT = 32,   // stealthed next to a Divine Shield / Ice Block: wait behind it, no opener into it
        RGF_RUPTURE_FIRST = 64  // Assassination: the first free finisher is Rupture (Hunger for Blood), then Slice and Dice
    };
    uint32 RogueBits(Ctx& c) { return uint32(Pm(c, PRM_ROGUE_FABLE)); }

    // rogue.owner (ROGUE_OWNER_R1.md; default 0 = behaviour unchanged): what the owner's Assassination rogue does that the
    // brain did not, measured on 119 owner 2v2 matches (with a Disc priest) against the bench rogue in the same comps
    enum : uint32
    {
        RGO_OPEN_HOLD = 1,      // stealth kept until the opener lands: the 6 s give-up counts time in reach, not the run-in
        RGO_STEALTH_WAIT = 2,   // an unseen arena enemy: wait in stealth by our healer, open on the stealther when it shows
        RGO_ENVENOM_FIRST = 4,  // Assassination: Envenom (Deadly Poison on the target) before Slice and Dice
        RGO_KIDNEY_HOLD = 8,    // Kidney Shot only in a kill window: target low, enemy healer in CC / out of sight / gone
        RGO_EVASION_TEAM = 16,  // Evasion below 85% under a physical attacker in team fights too (rogue.fable 8 is 1v1 only)
        RGO_KICK_HEALS = 32     // a healer's damage cast (Mind Blast, Smite, Holy Fire ...) is not kicked / stunned off
    };
    uint32 RogueOwner(Ctx& c) { return uint32(Pm(c, PRM_ROGUE_OWNER)); }
    std::unordered_map<uint64, std::pair<uint32, uint32>> g_rgReach;  // bot -> (first ms in reach, last ms in reach), stealthed
    // rogue.sap_react_ms (owner 2026-11-27: "rogue have instant reaction on sap"): a bot sapped 0.2-0.4 s after the target
    // came into Sap range (arena 112758, Sub rogue vs Red). A target must have been seen in Sap range this long first
    // (+0-50% per bot and target, so it is not a fixed beat); 0 = off. Symmetric: every bot rogue.
    std::unordered_map<uint64, std::pair<uint32, uint32>> g_rgSapSeen;  // bot^target -> (first ms seen in range, last ms)
    bool RogueSapReady(Ctx& c, Player* e)
    {
        uint32 const base = uint32(Pm(c, PRM_ROGUE_SAP_REACT_MS));
        if (!base)
            return true;
        uint64 const key = c.bot->GetGUID().GetRawValue() * 1000003ULL ^ e->GetGUID().GetRawValue();
        std::lock_guard<std::mutex> lock(g_rgLock);
        std::pair<uint32, uint32>& r = g_rgSapSeen[key];
        if (!r.first || c.now - r.second > 1500)
            r.first = c.now;
        r.second = c.now;
        uint32 const wait = base + uint32(key % 1000) * base / 2000;
        return c.now - r.first >= wait;
    }
    std::unordered_map<uint64, uint32> g_rgWaitSince;                // bot -> ms the stealth wait for an unseen enemy began

    // a spell that heals (direct, percent or over time): what a healer's Kick is for
    bool RogueHealSpell(SpellInfo const* si)
    {
        for (SpellEffectInfo const& eff : si->GetEffects())
        {
            if (eff.Effect == SPELL_EFFECT_HEAL || eff.Effect == SPELL_EFFECT_HEAL_PCT || eff.Effect == SPELL_EFFECT_HEAL_MAX_HEALTH)
                return true;
            if (eff.Effect == SPELL_EFFECT_APPLY_AURA &&
                (eff.ApplyAuraName == SPELL_AURA_PERIODIC_HEAL || eff.ApplyAuraName == SPELL_AURA_SCHOOL_ABSORB))
                return true;
        }
        return false;
    }

    // rogue.owner bit 32: a cast of an enemy healer that is neither a heal nor CC (Mind Blast / Smite / Holy Fire / Wrath)
    // is not worth the Kick: it locks a school the healer does not heal with (bench 2026-11-25: 8 of 16 Kicks went on a
    // Disc priest's Mind Blast; the owner kicked 12 times in 119 matches, never a Mind Blast)
    bool RogueSkipHealerCast(Ctx& c, Player* e, Spell* sp)
    {
        if (!(RogueOwner(c) & RGO_KICK_HEALS) || c.bot->getClass() != CLASS_ROGUE || !IsHealerP(e))
            return false;
        SpellInfo const* esi = sp->GetSpellInfo();
        return !esi->IsChanneled() && !BtPvp::IsCcSpell(esi) && !RogueHealSpell(esi);
    }

    // rogue.owner bit 8: the owner's Kidney Shots fell where they kill (247 Kidneys in 120 matches, 2.0 per match vs the
    // bot's 4.6): 38% with the enemy healer in CC (bot 26%), 32% on a target below 50% (bot 14%). Outside such a window
    // the combo points go into Envenom.
    bool RogueKidneyWindow(Ctx& c, Player* t, bool killWindow)
    {
        if (killWindow || Hp(t) < Pm(c, PRM_ROGUE_OWNER_KIDNEY_HP))
            return true;
        Player* eh = nullptr;
        for (Player* e : c.enemies)
            if (e != t && IsHealerP(e))
                eh = e;
        if (!eh)
            return true;  // no healer to heal it through (1v1, healer dead, or none in the comp)
        if (Controlled(eh) || InBreakableCc(eh) || HardCcLeft(eh) > 1000 || eh->HasAuraType(SPELL_AURA_MOD_SILENCE))
            return true;
        return Dist(eh, t) > 40.0f || !eh->IsWithinLOSInMap(t);
    }

    enum class RogueTree : uint8
    {
        Assa,
        Combat,
        Sub
    };

    // remaining ms of the longest stun on u (0 = none)
    int32 StunLeft(Unit* u)
    {
        int32 best = 0;
        for (AuraEffect const* eff : u->GetAuraEffectsByType(SPELL_AURA_MOD_STUN))
            best = std::max(best, eff->GetBase()->GetDuration());
        return best;
    }

    bool RogueDagger(Player* bot, WeaponAttackType at)
    {
        Item* w = bot->GetWeaponForAttack(at, true);
        return w && w->GetTemplate()->SubClass == ITEM_SUBCLASS_WEAPON_DAGGER;
    }

    bool RogueStealthed(Player* bot) { return bot->HasStealthAura(); }

    bool HasDeadlyPoison(Player* bot, Unit* t)
    {
        for (uint32 id : RG_DEADLY_AURAS)
            if (t->HasAura(id, bot->GetGUID()))
                return true;
        return false;
    }

    bool HasOwnBleed(Player* bot, Unit* t)
    {
        for (AuraEffect const* eff : t->GetAuraEffectsByType(SPELL_AURA_PERIODIC_DAMAGE))
        {
            if (eff->GetCasterGUID() != bot->GetGUID())
                continue;
            if (eff->GetSpellInfo()->Dispel == DISPEL_NONE && eff->GetSpellInfo()->SpellFamilyName == SPELLFAMILY_ROGUE)
                return true;
        }
        return false;
    }

    // Enemy whose weapon hurts us (Dismantle / Evasion make sense against it)
    bool WeaponClass(Player* e)
    {
        switch (e->getClass())
        {
            case CLASS_WARRIOR:
            case CLASS_ROGUE:
            case CLASS_HUNTER:
            case CLASS_DEATH_KNIGHT:
                return true;
            case CLASS_PALADIN:
            case CLASS_SHAMAN:
                return IsMeleeP(e);
            default:
                return false;
        }
    }

    // cat / bear: a physical melee without a weapon to Dismantle (Evasion still works on it)
    bool FeralForm(Player* e)
    {
        ShapeshiftForm f = e->GetShapeshiftForm();
        return f == FORM_CAT || f == FORM_BEAR || f == FORM_DIREBEAR;
    }

    // a damage-over-time Cloak of Shadows can remove (spell school; not a physical bleed: Rake / Rip / Rend / Garrote)
    bool MagicDot(Unit* u)
    {
        for (AuraType at : {SPELL_AURA_PERIODIC_DAMAGE, SPELL_AURA_PERIODIC_DAMAGE_PERCENT, SPELL_AURA_PERIODIC_LEECH})
            for (AuraEffect const* eff : u->GetAuraEffectsByType(at))
                if (eff->GetSpellInfo()->GetSchoolMask() != SPELL_SCHOOL_MASK_NORMAL)
                    return true;
        return false;
    }

    // A point 1.5 yd behind t (for Ambush / Garrote / Backstab)
    void BehindPoint(Unit* t, float& x, float& y, float& z)
    {
        float o = t->GetOrientation() + float(M_PI);
        x = t->GetPositionX() + std::cos(o) * 1.5f;
        y = t->GetPositionY() + std::sin(o) * 1.5f;
        z = t->GetPositionZ();
    }

    // ------------------------------------------------------------------------------------------------
    // stealth phase: owns the tick while we are stealthed (any auto attack would break stealth)
    // ------------------------------------------------------------------------------------------------
    bool RogueOpener(Ctx& c, Player* t, RogueTree tree)
    {
        Player* bot = c.bot;
        bool behind = t->isInBack(bot);
        bool dagger = RogueDagger(bot, BASE_ATTACK);
        if (!bot->IsWithinMeleeRange(t))
            return false;
        // Premeditation (no GCD) first
        if (bot->GetComboPoints(t) <= uint8(Pm(c, PRM_ROGUE_PREMED_MAX_CP)))
            Cast(c, t, RG_PREMED, "premeditation");
        // Cheap Shot while the opening stun DR is free and the target is not already controlled
        if (!Controlled(t) && !PhysImmune(t) && BtPvp::DrAllows(t, RG_CHEAP) && Cast(c, t, RG_CHEAP, "cheap shot (opener)"))
            return true;
        bool caster = t->getPowerType() == POWER_MANA && !IsMeleeP(t);
        if (behind && caster && Cast(c, t, RG_GARROTE, "garrote (opener, silence)"))
            return true;
        if (behind && dagger && Cast(c, t, RG_AMBUSH, "ambush (opener)"))
            return true;
        if (behind && Cast(c, t, RG_GARROTE, "garrote (opener)"))
            return true;
        (void)tree;
        return false;
    }

    // ------------------------------------------------------------------------------------------------
    // ml7 poisons by matchup: a 3 s item cast, so only out of combat while stealthed and nobody is within 15 yd (the
    // stealth approach of a duel); the enchant lasts an hour, the body's ImbueWithPoisonAction re-applies Instant /
    // Deadly only on an empty weapon. Off hand: Crippling Poison vs a ranged / caster target (it kites us); main hand:
    // Wound Poison vs a healer. Otherwise the body's Instant / Deadly stay.
    // ------------------------------------------------------------------------------------------------
    uint32 const RG_WOUND_ITEMS[] = {43235, 43234, 22055, 10922, 10921, 10920, 10918};  // Wound Poison VII .. I
    uint32 const RG_CRIPPLING_ITEM = 3775;
    uint32 const RG_DEADLY_ITEMS[] = {43233, 43232, 22054, 22053, 20844, 8985, 8984, 2893, 2892};  // Deadly Poison IX .. I
    std::unordered_map<uint64, uint32> g_rgPoisonTry;
    std::unordered_map<uint64, uint32> g_rgFlagSince;  // bot -> ms it reached the duel flag without seeing anybody

    uint32 PoisonEnchantOf(Item* poison)
    {
        ItemTemplate const* p = poison->GetTemplate();
        for (uint8 i = 0; i < MAX_ITEM_PROTO_SPELLS; ++i)
            if (p->Spells[i].SpellId > 0)
                if (SpellInfo const* si = sSpellMgr->GetSpellInfo(p->Spells[i].SpellId))
                    for (SpellEffectInfo const& eff : si->GetEffects())
                        if (eff.Effect == SPELL_EFFECT_ENCHANT_ITEM_TEMPORARY)
                            return uint32(eff.MiscValue);
        return 0;
    }

    bool RoguePoisons(Ctx& c, Player* t)
    {
        Player* bot = c.bot;
        if (bot->IsInCombat() || Casting(bot))
            return false;
        for (Player* e : c.enemies)
            if (Dist(bot, e) < 15.0f)
                return false;
        {
            std::lock_guard<std::mutex> lock(g_rgLock);
            uint32& last = g_rgPoisonTry[bot->GetGUID().GetRawValue()];
            if (last && c.now - last < 4000)
                return false;
        }
        struct Want
        {
            uint8 slot;
            Item* poison;
        };
        std::vector<Want> wants;
        // ladder fix: Wound Poison also vs the self-healing classes (Arms healed 15k per duel vs the brain Sub rogue:
        // Enraged Regeneration, Second Wind, potions; rogues went 1-3 of 16 vs Arms). The bench clears the bags, so a
        // rogue without any Wound Poison gets one stack of the top rank.
        // owner rule (2026-11-14): the 50% healing reduction is ALWAYS on - every class (mage / warlock: potions, Drain
        // Life, healthstones) except a rogue or a hunter (no self healing, Instant / Deadly hit harder); no target yet =
        // Wound Poison as the default
        uint8 tc = t ? t->getClass() : 0;
        bool wound = tc != CLASS_ROGUE && tc != CLASS_HUNTER;
        bool assa = AiFactory::GetPlayerSpecTab(bot) == 0;
        // first poison of a list in the bags; the top rank is added when none is there (the bench clears the bags)
        auto findPoison = [&](uint32 const* ids, size_t n) -> Item*
        {
            for (size_t i = 0; i < n; ++i)
                if (Item* it = c.ai->FindConsumable(ids[i]))
                    return it;
            if (bot->GetLevel() >= 80 && bot->AddItem(ids[0], 5))
                return c.ai->FindConsumable(ids[0]);
            return nullptr;
        };
        // (A/B 2026-11-16, Assa main hand vs casters, 32 duels per cell: Wound beat Mind-numbing and Crippling - vs
        // Shadow priest 27/32 vs 5/16 and 4/32, vs Frost mage 10/64 vs 4/32 and 3/32, Affliction 31/32 vs 30 / 29)
        // ... but vs a hunter (no Wound by the owner rule) Crippling on the Assa main hand sticks to the kiter: 28/32 vs
        // 47/64 with the body's poison
        if (wound)
        {
            if (Item* mh = findPoison(RG_WOUND_ITEMS, std::size(RG_WOUND_ITEMS)))
                wants.push_back({EQUIPMENT_SLOT_MAINHAND, mh});
        }
        else if (assa && tc == CLASS_HUNTER)
            if (Item* mh = findPoison(&RG_CRIPPLING_ITEM, 1))
                wants.push_back({EQUIPMENT_SLOT_MAINHAND, mh});
        // (Wound Poison first: one 3 s imbue fits before the opener, the second often does not - v145 vs Fire mage:
        // Crippling went on first in 4 of 13 rounds and the main hand kept the body's Instant Poison)
        // rogue fix: Deadly Poison on the off hand. Assassination always (Envenom needs Deadly on the target; ladder 2:
        // the off hand kept a stale Crippling Poison from an earlier caster duel in 100% of the Assa duels, 0 Envenoms
        // vs every non-melee, 0.7 vs Ret), the other trees vs a melee (Crippling only slows a target that is on us anyway).
        // A/B (32 duels per cell, sides swapped): Assa vs Arms 8 -> 13, vs Frost mage 3% -> 16%
        bool deadlyOh = assa || (t && IsMeleeP(t));
        if (deadlyOh)
        {
            Item* dp = findPoison(RG_DEADLY_ITEMS, std::size(RG_DEADLY_ITEMS));
            // Assa: before the Wound Poison (one 3 s imbue fits the duel countdown)
            if (dp)
                wants.insert(assa ? wants.begin() : wants.end(), Want{EQUIPMENT_SLOT_OFFHAND, dp});
        }
        else if (t && !IsMeleeP(t))
            if (Item* cr = c.ai->FindConsumable(RG_CRIPPLING_ITEM))
                wants.push_back({EQUIPMENT_SLOT_OFFHAND, cr});
        for (Want const& w : wants)
        {
            Item* weapon = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, w.slot);
            uint32 ench = PoisonEnchantOf(w.poison);
            if (!weapon || !ench || weapon->GetEnchantmentId(TEMP_ENCHANTMENT_SLOT) == ench)
                continue;
            if (MovingNow(bot))
                StopMove(c);
            {
                std::lock_guard<std::mutex> lock(g_rgLock);
                g_rgPoisonTry[bot->GetGUID().GetRawValue()] = c.now;
            }
            c.ai->ImbueItem(w.poison, w.slot);
            // rogue.fable bit 1: ImbueItem only queues the item use, so Casting() is still false here and the loop went on
            // to the next poison, whose cast then replaced this one (replays 11-17/18: "cs 57973, cx 57973, cs 57978" in
            // one tick - in the first duel of every pairing the Assassination off hand never got its Deadly Poison:
            // 0 Envenoms, 34% vs Arms against 76% with it). One imbue per call; the 4 s gap above covers the queue.
            if (Casting(bot) || (RogueBits(c) & RGF_POISON_ONE))
            {
                Act(c, w.slot == EQUIPMENT_SLOT_MAINHAND ? (wound ? "wound poison (main hand)" : "crippling poison (main hand)")
                   : deadlyOh ? "deadly poison (off hand)" : "crippling poison (off hand)");
                return true;
            }
        }
        return false;
    }

    bool RogueStealthPhase(Ctx& c, Player* t, RogueTree tree)
    {
        Player* bot = c.bot;
        BotState& s = *c.s;
        // the target may be in our own Sap (MeleeTarget then hands us nothing): keep working on the nearest enemy
        if (!t)
            for (Player* e : c.enemies)
                if (!t || Dist(bot, e) < Dist(bot, t))
                    t = e;
        SetState(c, St::Approach);
        if (!t)
        {
            // enemy unseen (stealthed rogue / druid): walk to where we last saw it
            for (Ctx::Ghost const& g : c.hidden)
                if (g.age < 10000)
                {
                    MoveTo(c, g.x, g.y, g.z, "stealth to last seen");
                    return true;
                }
            // rogue fix: a duel against a stealthed rogue / prowling druid that we never saw - both waited at their start
            // spots for the whole 150 s (ladder 2: rogue mirrors 10-14 draws of 16). Walk to the duel flag (the midpoint)
            // like a player; still nobody there after 6 s: drop Stealth and fight in the open.
            if (c.bounded)
            {
                uint64 key = bot->GetGUID().GetRawValue();
                float fx = bot->GetPositionX() - c.bx, fy = bot->GetPositionY() - c.by;
                if (fx * fx + fy * fy > 9.0f)
                {
                    {
                        std::lock_guard<std::mutex> lock(g_rgLock);
                        g_rgFlagSince.erase(key);
                    }
                    MoveTo(c, c.bx, c.by, bot->GetPositionZ(), "stealth to duel flag");
                    return true;
                }
                bool drop = false;
                {
                    std::lock_guard<std::mutex> lock(g_rgLock);
                    uint32& since = g_rgFlagSince[key];
                    if (!since)
                        since = c.now;
                    else if (c.now - since > 6000)
                    {
                        drop = true;
                        since = 0;
                    }
                }
                if (drop)
                {
                    bot->RemoveAurasByType(SPELL_AURA_MOD_STEALTH);
                    Act(c, "unstealth (nobody at the duel flag)");
                    return true;
                }
            }
            if (MovingNow(bot) && s.moving)
                StopMove(c);
            return true;
        }
        if (RoguePoisons(c, t))
            return true;
        float d = Dist(bot, t);
        // 2v2: Sap an out-of-combat enemy that is not our kill target (their healer) on the way
        if (c.enemies.size() > 1)
            for (Player* e : c.enemies)
                if (e != t && !e->IsInCombat() && !Controlled(e) && Dist(bot, e) < 10.0f && BtPvp::DrAllows(e, RG_SAP) &&
                    RogueSapReady(c, e) &&
                    Cast(c, e, RG_SAP, "sap (second enemy)"))
                    return true;
        // rogue.owner bit 2: an arena enemy we cannot see (a prowling druid / stealthed rogue). The owner waited in stealth
        // and opened on the stealther once it showed (vs Feral / rogue comps: opener on the DPS 33 of 44, at 13.9 s vs
        // 10.5 s in open comps); the bot ran at the visible healer and opened on it at 7.6 s (28 of 42) - then the Feral
        // Pounced it or our priest: vs Feral + Disc the bot rogue died first in 22 of 28 matches. Stay by our healer
        // (Sap still allowed) up to rogue.owner_wait_ms, then the Cheap Shot goes on whoever came for her.
        if ((RogueOwner(c) & RGO_STEALTH_WAIT) && c.bg && c.bg->isArena() && c.healer && c.healer != bot && c.healer->IsAlive())
        {
            uint64 key = bot->GetGUID().GetRawValue();
            uint32 waitSince = 0;
            {
                std::lock_guard<std::mutex> lock(g_rgLock);
                auto it = g_rgWaitSince.find(key);
                if (it != g_rgWaitSince.end())
                    waitSince = it->second;
            }
            // a visible enemy DPS at our healer while we waited: it is the opener target (the peel and the kill)
            Player* came = nullptr;
            if (waitSince)
                for (Player* e : c.enemies)
                    if (!IsHealerP(e) && Dist(e, c.healer) < 12.0f && !Controlled(e) && (!came || Dist(bot, e) < Dist(bot, came)))
                        came = e;
            if (came)
            {
                t = came;
                d = Dist(bot, t);
            }
            else if (EnemyUnseen(c) && IsHealerP(t) && (!waitSince || c.now - waitSince < uint32(Pm(c, PRM_ROGUE_OWNER_WAIT_MS))))
            {
                if (!waitSince)
                {
                    std::lock_guard<std::mutex> lock(g_rgLock);
                    g_rgWaitSince[key] = c.now;
                }
                if (Dist(bot, c.healer) > 6.0f)
                    MoveTo(c, c.healer->GetPositionX(), c.healer->GetPositionY(), c.healer->GetPositionZ(), "stealth wait by our healer (unseen enemy)");
                else if (MovingNow(bot) && s.moving)
                    StopMove(c);
                return true;
            }
        }
        bool sapped = InBreakableCc(t);
        // our target sapped (duel): pool energy to full, then open from behind
        if (sapped && bot->GetPower(POWER_ENERGY) < 90 && HardCcLeft(t) > 2500)
        {
            float x, y, z;
            BehindPoint(t, x, y, z);
            if (bot->GetDistance(x, y, z) > 1.5f)
                MoveTo(c, x, y, z, "behind sapped target");
            else if (MovingNow(bot))
                StopMove(c);
            return true;
        }
        // rogue.fable bit 32: the target sits in Divine Shield / Ice Block / Hand of Protection - Garrote went into the
        // Ice Block 0.28 times per block (stealth gone, nothing landed). Wait behind it and open as it ends.
        if ((RogueBits(c) & RGF_IMMUNE_WAIT) && (DamageImmune(t) || PhysImmune(t)) && d < 12.0f)
        {
            float x, y, z;
            BehindPoint(t, x, y, z);
            if (bot->GetDistance(x, y, z) > 1.5f)
                MoveTo(c, x, y, z, "behind immune target (stealth)");
            else if (MovingNow(bot))
                StopMove(c);
            return true;
        }
        // far: Sprint (target out of reach and moving), Shadowstep into the opener
        // s150: also against a standing target (a duel opens at 25 yd: Combat vs Fire mage reached melee ~10-19 s in, the mage kites)
        if (d > Pm(c, PRM_ROGUE_SPRINT_STEALTH_YD) && !bot->HasAura(Rank(c, RG_SPRINT)))
            Cast(c, bot, RG_SPRINT, "sprint (stealth approach)");
        if (d > 8.0f && d < 25.0f && Cast(c, t, RG_SHADOWSTEP, "shadowstep (opener)"))
            return true;
        if (RogueOpener(c, t, tree))
            return true;
        // Sap our own target when it is out of combat and we lack energy (duel opener: Sap -> pool -> Cheap Shot)
        if (!t->IsInCombat() && bot->GetPower(POWER_ENERGY) < uint32(Pm(c, PRM_ROGUE_SAP_POOL_ENERGY)) && c.enemies.size() == 1 && !sapped &&
            BtPvp::DrAllows(t, RG_SAP) && RogueSapReady(c, t) && Cast(c, t, RG_SAP, "sap (pool for opener)"))
            return true;
        // approach: behind the target when an Ambush / Garrote opener is all we have, else straight
        bool wantBehind = !BtPvp::DrAllows(t, RG_CHEAP) || Controlled(t);
        if (bot->IsWithinMeleeRange(t) && !wantBehind)
        {
            // in reach but the opener failed (energy): wait for it, facing the target
            if (MovingNow(bot) && s.moving)
                StopMove(c);
            Face(bot, t);
            // still nothing after 3 s in reach: break stealth with a normal attack
            // rogue.owner bit 1: stSince is the start of the Approach state - the whole run-in from the arena gate. On the
            // bench the run-in alone took ~6 s, so a Sap (1 s global cooldown) or a short wait for energy at the target
            // ended the stealth with a white hit: 2026-11-25 only 10 of 34 Assa matches opened with Cheap Shot / Garrote /
            // Ambush (12% of 533 bench matches), the owner 98 of 119 (82%). The give-up now counts time in reach.
            uint32 since = s.stSince;
            if (RogueOwner(c) & RGO_OPEN_HOLD)
            {
                std::lock_guard<std::mutex> lock(g_rgLock);
                std::pair<uint32, uint32>& r = g_rgReach[bot->GetGUID().GetRawValue()];
                if (!r.first || c.now - r.second > 1000)
                    r.first = c.now;
                r.second = c.now;
                since = r.first;
            }
            if (c.now - since > 6000)
                return false;
            return true;
        }
        // mv4: a target at / over the fight-area edge (Blink): no clamped approach point, follow it directly
        if (ChaseOverEdge(c, t, "stealth chase (area edge)"))
            return true;
        float x = t->GetPositionX(), y = t->GetPositionY(), z = t->GetPositionZ();
        if (wantBehind || (d < 8.0f && !t->isMoving()))
            BehindPoint(t, x, y, z);
        if (t->isMoving() && d > 4.0f)
            MoveTo(c, t->GetPositionX(), t->GetPositionY(), t->GetPositionZ(), "stealth chase");
        else
            MoveTo(c, x, y, z, "stealth approach");
        return true;
    }

    // Retaliation (warrior, 12 s) counters melee attacks from the front: stop swinging and walk behind the target.
    // true = we own the tick (no attack this tick).
    // ladder fix: a target that keeps turning to face us cannot be got behind - after 1.5 s of chasing (Retaliation) the
    // rogue sets it up instead (Gouge / Kidney / Dismantle) and otherwise fights from the front; the rear orbit gives up
    // for 10 s after two failed attempts (brain ladder v140: Sub / Assa / Combat 1-2 of 16 vs Arms, ~580 "move behind"
    // decisions per 16 duels chasing a warrior that turned with us)
    std::unordered_map<uint64, uint32> g_rgRetalStart;    // bot -> first ms of the current Retaliation chase
    std::unordered_map<uint64, uint32> g_rgRearFails;     // bot -> failed rear repositions in a row
    std::unordered_map<uint64, uint32> g_rgRearBlockedTo; // bot -> no rear repositioning until this ms
    std::unordered_map<uint64, uint32> g_rgRearCounted;   // bot -> start ms of the last reposition already counted

    bool RetaliationFront(Ctx& c, Player* t)
    {
        Player* bot = c.bot;
        uint64 key = bot->GetGUID().GetRawValue();
        if (!t->HasAura(W_RETALIATION) || t->isInBack(bot) || Dist(bot, t) > 8.0f || Controlled(t))
        {
            std::lock_guard<std::mutex> lock(g_rgLock);
            g_rgRetalStart.erase(key);
            return false;
        }
        uint32 start;
        {
            std::lock_guard<std::mutex> lock(g_rgLock);
            uint32& s0 = g_rgRetalStart[key];
            if (!s0)
                s0 = c.now;
            start = s0;
        }
        if (c.now - start > uint32(Pm(c, PRM_ROGUE_RETAL_CHASE_MS)))
        {
            // the chase failed: put it in control (it cannot counter while incapacitated / stunned), or take its weapon
            if (bot->IsWithinMeleeRange(t))
            {
                if (BtPvp::DrAllows(t, Rank(c, RG_GOUGE)) && Cast(c, t, RG_GOUGE, "gouge (retaliation)"))
                    return true;
                if (bot->GetComboPoints(t) >= 2 && BtPvp::DrAllows(t, Rank(c, RG_KIDNEY)) && Cast(c, t, RG_KIDNEY, "kidney (retaliation)"))
                    return true;
                if (Cast(c, t, RG_DISMANTLE, "dismantle (retaliation)"))
                    return true;
            }
            return false;  // fight from the front
        }
        if (bot->GetVictim())
            bot->AttackStop();
        if (!Rooted(bot))
        {
            float x, y, z;
            BehindPoint(t, x, y, z);
            MoveTo(c, x, y, z, "behind (retaliation)");
        }
        return true;
    }

    bool RogueTricksT(Ctx& c, Player* t, bool killWindow, RogueTree tree);
    bool RogueRotationT(Ctx& c, Player* t, bool killWindow, RogueTree tree);

    // ml5 rear position: attacks from the front get parried / blocked (and Backstab / Ambush need the back). A stunned /
    // controlled target: always walk behind it; a free weapon class: a reposition at most every 3.5 s, held up to 1.2 s
    // (ml2 vs Arms: the old rogue "rear orbit" 7 per duel, the brain stood in front)
    std::unordered_map<uint64, uint32> g_rgBehindStart;

    bool RogueWantsBehind(Ctx& c, Player* t)
    {
        Player* bot = c.bot;
        if (!t)
            return false;
        uint64 key = bot->GetGUID().GetRawValue();
        if (t->isInBack(bot))
        {
            std::lock_guard<std::mutex> lock(g_rgLock);
            g_rgRearFails[key] = 0;  // got behind: the orbit works against this target
            return false;
        }
        if (Rooted(bot) || !bot->IsWithinMeleeRange(t) || DamageImmune(t))
            return false;
        std::lock_guard<std::mutex> lock(g_rgLock);
        uint32& start = g_rgBehindStart[key];
        if (start && c.now - start < 1200)
            return true;  // reposition in progress
        bool held = StunLeft(t) > 800 || Controlled(t);
        // ladder fix: a reposition that ended still in front (we are here, not behind) is a failure; two in a row against
        // a free target: no rear orbit for 10 s
        uint32& fails = g_rgRearFails[key];
        uint32& counted = g_rgRearCounted[key];
        if (start && counted != start)
        {
            ++fails;
            counted = start;
        }
        if (!held && g_rgRearBlockedTo[key] > c.now)
            return false;
        if (!held && fails >= 2)
        {
            g_rgRearBlockedTo[key] = c.now + 10000;
            fails = 0;
            return false;
        }
        if (held || (WeaponClass(t) && (!start || c.now - start > 3500)))
        {
            start = c.now;
            return true;
        }
        return false;
    }

    // ------------------------------------------------------------------------------------------------
    // upkeep + defensives (before the role layer's attack / chase)
    // ------------------------------------------------------------------------------------------------
    bool RogueMaintainT(Ctx& c, Player* t, RogueTree tree)
    {
        Player* bot = c.bot;
        if (RogueStealthed(bot))
            return RogueStealthPhase(c, t, tree);
        if (RogueOwner(c) & RGO_STEALTH_WAIT)
        {
            std::lock_guard<std::mutex> lock(g_rgLock);
            g_rgWaitSince.erase(bot->GetGUID().GetRawValue());
        }
        // owner rule: poisons (Wound Poison on the main hand) also before a fight that does not start from stealth (world
        // fights, BGs, a reset that dropped stealth); re-applied whenever the enchant is gone
        if (!bot->IsInCombat() && RoguePoisons(c, t))
            return true;
        // not in combat yet (duel start / after a reset): Stealth when the enemy is not right on us
        Player* closest = nullptr;
        for (Player* e : c.enemies)
            if (!closest || Dist(bot, e) < Dist(bot, closest))
                closest = e;
        if (!bot->IsInCombat() && closest && Dist(bot, closest) > Pm(c, PRM_ROGUE_STEALTH_MIN_YD) && Cast(c, bot, RG_STEALTH, "stealth"))
            return true;

        float hp = Hp(bot);
        // physical attackers on us (melee in reach / a hunter shooting us)
        // rogue fix: a cat / bear counts too (WeaponClass() leaves druids out for Dismantle, so the brain never used
        // Evasion vs Feral - ladder 0-1 of 16 for Assa / Sub - and spent Cloak on Rake / Rip, which it cannot remove)
        Player* phys = nullptr;
        bool burst = false;
        for (Player* e : c.enemies)
        {
            if (Controlled(e) || InBreakableCc(e) || e->HasAuraType(SPELL_AURA_MOD_DISARM))
                continue;
            bool onUs = e->GetVictim() == bot || e->GetTarget() == bot->GetGUID();
            if (!onUs)
                continue;
            if (((WeaponClass(e) || FeralForm(e)) && Dist(e, bot) < 6.0f) ||
                (e->getClass() == CLASS_HUNTER && Dist(e, bot) < 35.0f))
                phys = e;
            if (e->HasAura(1719) || e->HasAura(13750) || e->HasAura(51271) || e->HasAura(12292) || e->HasAura(R_AVENGING) ||
                e->HasAura(51713) || e->HasAura(49016) || e->HasAura(A_BLADESTORM) ||
                e->HasAura(50334))
                burst = true;
        }
        // Evasion vs a physical attacker that bursts or while we drop
        // rogue.fable bit 8: in a 1v1 the 15 s belong to the first half of the fight - below 85% instead of 60% (replays:
        // first Evasion 10-15 s after the first hit; vs Feral 28% won with it above 80%, 17% at 60-79%; vs Arms 48% / 36%)
        float evasionHp = Pm(c, PRM_ROGUE_EVASION_HP);
        if ((RogueBits(c) & RGF_EVASION_EARLY) && c.enemies.size() == 1)
            evasionHp = std::max(evasionHp, 85.0f);
        // rogue.owner bit 16: the owner's Evasion went out at 86% own health on average (145 casts), the bot's at 71%
        if (RogueOwner(c) & RGO_EVASION_TEAM)
            evasionHp = std::max(evasionHp, 85.0f);
        if (phys && (hp < evasionHp || burst) && !bot->HasAura(Rank(c, RG_EVASION)) && Cast(c, bot, RG_EVASION, "evasion"))
            return false;  // off-GCD
        // Vanish when low and losing: back into the opener (Cheap Shot resets the fight)
        bool losing = !t || Hp(t) > hp + Pm(c, PRM_ROGUE_VANISH_MARGIN);
        if (hp < Pm(c, PRM_ROGUE_VANISH_HP) && losing && !bot->HasAura(Rank(c, RG_EVASION)))
        {
            if (Cast(c, bot, RG_VANISH, "vanish (low)"))
                return true;
            // Preparation: Vanish / Evasion back
            if (OnCd(bot, Rank(c, RG_VANISH)) && Cast(c, bot, RG_PREP, "preparation (vanish back)"))
                return true;
        }
        // rogue.fable bit 4: a caster / hunter out of reach and we sit in a magic root (or a magic snare has held us off
        // for about as long as the role layer waits before the medallion): Cloak of Shadows. Cloak is on the global
        // cooldown, the medallion is not - right after a Cheap Shot / Mutilate the medallion went first and the Cloak
        // 0.1 s later (vs Frost mage: medallion on a root / snare 0.6 per duel, then 5.8 s in Deep Freeze). While only the
        // global cooldown is in the way of the Cloak the tick is kept from the role layer.
        if ((RogueBits(c) & RGF_ROOT_CLOAK) && t && !IsMeleeP(t) && !bot->IsWithinMeleeRange(t) && Dist(bot, t) > 5.5f &&
            !DamageImmune(t))
        {
            uint32 cloak = Rank(c, RG_CLOAK);
            SpellInfo const* csi = cloak && !OnCd(bot, cloak) ? sSpellMgr->GetSpellInfo(cloak) : nullptr;
            if (csi)
            {
                int32 rootMs = 0;
                bool magicSnare = false;
                for (AuraEffect const* eff : bot->GetAuraEffectsByType(SPELL_AURA_MOD_ROOT))
                    if (eff->GetSpellInfo()->Dispel == DISPEL_MAGIC)
                        rootMs = std::max(rootMs, eff->GetBase()->GetDuration());
                for (AuraEffect const* eff : bot->GetAuraEffectsByType(SPELL_AURA_MOD_DECREASE_SPEED))
                    if (eff->GetSpellInfo()->Dispel == DISPEL_MAGIC && eff->GetBase()->GetDuration() > 1500)
                        magicSnare = true;
                uint32 since = c.s->deadZoneSince;
                bool snareHeld = !Rooted(bot) && magicSnare && since &&
                                 c.now - since + 600 > uint32(Pm(c, PRM_MELEE_DEADZONE_MS));
                if (rootMs > 800 || snareHeld)
                {
                    if (Cast(c, bot, RG_CLOAK, rootMs > 800 ? "cloak (root, kiter)" : "cloak (snare, kiter)"))
                        return false;
                    if (rootMs > 800 && csi->StartRecoveryTime && bot->GetGlobalCooldownMgr().HasGlobalCooldown(csi))
                        return true;
                }
            }
        }
        // Cloak of Shadows off a magic root / snare while the target is out of reach, or vs DoTs when low
        if (t && !bot->IsWithinMeleeRange(t) && Rooted(bot) && Dist(bot, t) > 6.0f)
        {
            bool magicRoot = false;
            for (AuraEffect const* eff : bot->GetAuraEffectsByType(SPELL_AURA_MOD_ROOT))
                if (eff->GetSpellInfo()->Dispel == DISPEL_MAGIC)
                    magicRoot = true;
            if (magicRoot && Cast(c, bot, RG_CLOAK, "cloak (root)"))
                return false;
        }
        if (hp < Pm(c, PRM_ROGUE_CLOAK_DOT_HP) && MagicDot(bot) && !phys && Cast(c, bot, RG_CLOAK, "cloak (dots, low)"))
            return false;
        // ml3: Retaliation counters attacks from the front only - get behind, no swing from the front (ml2 Sub vs Arms:
        // Retaliation 0.84 per duel into our front)
        if (t && RetaliationFront(c, t))
            return true;
        // ml3: offensive Vanish - the opening stun DR is free, Kidney is down or DR'd: Vanish -> Cheap Shot re-opens the
        // stun lock (old Sub: Vanish 1.6 per duel, ml2 brain 0.4)
        if (t && bot->IsWithinMeleeRange(t) && StunLeft(t) == 0 && !Controlled(t) && !PhysImmune(t) && Hp(t) > Pm(c, PRM_ROGUE_REOPEN_TGT_HP) &&
            hp > Pm(c, PRM_ROGUE_REOPEN_SELF_HP) && BtPvp::DrAllows(t, RG_CHEAP) && bot->GetPower(POWER_ENERGY) >= uint32(Pm(c, PRM_ROGUE_REOPEN_ENERGY)) &&
            (OnCd(bot, Rank(c, RG_KIDNEY)) || !BtPvp::DrAllows(t, Rank(c, RG_KIDNEY))) && !bot->HasAura(RG_DANCE) &&
            !(tree == RogueTree::Sub && !OnCd(bot, Rank(c, RG_DANCE))) && Cast(c, bot, RG_VANISH, "vanish (re-open)"))
            return true;
        // ml5: walk behind the target (the role layer's chase would keep us in front); the rotation still runs
        if (t && !InBreakableCc(t) && RogueWantsBehind(c, t))
        {
            float x, y, z;
            BehindPoint(t, x, y, z);
            MoveTo(c, x, y, z, "behind (rear)");
            if (bot->GetVictim() != t || !bot->HasUnitState(UNIT_STATE_MELEE_ATTACKING))
            {
                bot->SetSelection(t->GetGUID());
                bot->Attack(t, true);
            }
            // only when already facing it: Cast() would stop the walk to turn
            bool kw = Hp(t) < 45.0f;
            if (bot->HasInArc(float(M_PI) * 0.8f, t) && !RogueTricksT(c, t, kw, tree))
                RogueRotationT(c, t, kw, tree);
            return true;
        }
        return false;
    }

    // ------------------------------------------------------------------------------------------------
    // control + cooldowns
    // ------------------------------------------------------------------------------------------------
    bool RogueTricksT(Ctx& c, Player* t, bool killWindow, RogueTree tree)
    {
        Player* bot = c.bot;
        if (!t)
            return false;
        uint8 cp = bot->GetComboPoints(t);
        bool inMelee = bot->IsWithinMeleeRange(t);
        float hp = Hp(bot);

        // a cast on the target while Kick is down: Kidney (2+ points) or Gouge
        Spell* sp = t->GetCurrentSpell(CURRENT_GENERIC_SPELL);
        if (!sp)
            sp = t->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
        if (sp && inMelee && OnCd(bot, Rank(c, RG_KICK)) && !RogueSkipHealerCast(c, t, sp) &&
            (IsHealerP(t) || BtPvp::IsCcSpell(sp->GetSpellInfo()) || sp->GetCastTime() >= 1500 || sp->GetSpellInfo()->IsChanneled()))
        {
            if (cp >= 2 && !Controlled(t) && Cast(c, t, RG_KIDNEY, "kidney shot (interrupt)"))
                return true;
            if (!Controlled(t) && Cast(c, t, RG_GOUGE, "gouge (interrupt)"))
                return true;
        }

        // rogue fix: a Kidney chain waiting at the end of a stun keeps its energy (ladder 2, Assa: Dismantle
        // went out in 73-75% of the 0.5-3 s gaps between Cheap Shot and Kidney; Dismantle comes after the Kidney instead)
        uint32 kidney = Rank(c, RG_KIDNEY);
        bool kidneyWaits = kidney && cp >= 3 && !PhysImmune(t) && BtPvp::DrAllows(t, kidney) &&
                           (!OnCd(bot, kidney) || bot->GetSpellCooldownDelay(kidney) < 1500);
        // Dismantle vs a weapon class out of a stun (its weapon is its damage)
        if (inMelee && WeaponClass(t) && StunLeft(t) == 0 && !kidneyWaits && !t->HasAuraType(SPELL_AURA_MOD_DISARM) && Hp(t) > Pm(c, PRM_ROGUE_DISMANTLE_TGT_HP) &&
            !PhysImmune(t) && BtPvp::DrAllows(t, Rank(c, RG_DISMANTLE)) &&
            Cast(c, t, RG_DISMANTLE, "dismantle"))
            return false;  // off-GCD

        // Blind as a reset: we are losing the trade, no Vanish, target clean of DoTs (they would break it)
        if (hp < Pm(c, PRM_ROGUE_BLIND_HP) && Hp(t) > hp + Pm(c, PRM_ROGUE_BLIND_MARGIN) && OnCd(bot, Rank(c, RG_VANISH)) && !BtPvp::HasDamageOverTime(t) &&
            !Controlled(t) && Cast(c, t, RG_BLIND, "blind (reset)"))
            return true;
        // kill window, team fight: Blind the enemy healer (not DoT'd)
        if (killWindow && c.enemies.size() > 1)
            for (Player* e : c.enemies)
                if (e != t && IsHealerP(e) && !Controlled(e) && !InBreakableCc(e) && !BtPvp::HasDamageOverTime(e) &&
                    Cast(c, e, RG_BLIND, "blind enemy healer (kill window)"))
                    return true;

        // stick: Sprint after a runner, Deadly Throw (snare) with points on a target out of reach
        float d = Dist(bot, t);
        if (!inMelee && d > Pm(c, PRM_ROGUE_SPRINT_CHASE_YD) && t->isMoving() && !Rooted(bot) && Cast(c, bot, RG_SPRINT, "sprint (chase)"))
            return false;
        if (!inMelee && d > 8.0f && cp >= 1 && !Slowed(t) && Cast(c, t, RG_DEADLYTHROW, "deadly throw (snare)"))
            return true;
        if (!inMelee && d > 8.0f && d < 10.0f && (Slowed(bot) || Rooted(bot)) && Cast(c, t, RG_SPREE, "killing spree (gap)"))
            return true;

        // cooldowns once engaged and the target is hittable
        if (inMelee && !DamageImmune(t) && !PhysImmune(t))
        {
            uint32 energy = bot->GetPower(POWER_ENERGY);
            if (tree == RogueTree::Combat)
            {
                Cast(c, bot, RG_FLURRY, "blade flurry");
                if (energy < uint32(Pm(c, PRM_ROGUE_ADRENALINE_ENERGY)) && (killWindow || Hp(t) < 80.0f) && Cast(c, bot, RG_ADRENALINE, "adrenaline rush"))
                    return false;
                if ((killWindow || Hp(t) < Pm(c, PRM_ROGUE_SPREE_TGT_HP)) && StunLeft(t) == 0 && Cast(c, t, RG_SPREE, "killing spree"))
                    return true;
            }
            // ml3: 50 energy is enough (Cheap Shot 40 / Premeditation), the rotation pools for it
            if (tree == RogueTree::Sub && energy >= uint32(Pm(c, PRM_ROGUE_DANCE_ENERGY)) && StunLeft(t) < 500 && !Controlled(t) &&
                (BtPvp::DrAllows(t, RG_CHEAP) || RogueDagger(bot, BASE_ATTACK)) && Cast(c, bot, RG_DANCE, "shadow dance"))
            {
                Cast(c, t, RG_PREMED, "premeditation (dance)");
                return false;
            }
            // (the bleed is checked on the spell target: cast at the enemy - cast at ourselves it never went out)
            if (tree == RogueTree::Assa && !bot->HasAura(RG_HFB_BUFF) && HasOwnBleed(bot, t) &&
                Cast(c, t, RG_HFB, "hunger for blood"))
                return true;
            // Preparation: Vanish spent (and Evasion or Shadowstep) - a second re-open / escape
            if (OnCd(bot, Rank(c, RG_VANISH)) && (OnCd(bot, Rank(c, RG_EVASION)) || hp < Pm(c, PRM_ROGUE_PREP_HP) || killWindow) &&
                Cast(c, bot, RG_PREP, "preparation"))
                return true;
        }
        return false;
    }

    // ------------------------------------------------------------------------------------------------
    // rotation: stun lock, finishers, generators
    // ------------------------------------------------------------------------------------------------
    bool RogueRotationT(Ctx& c, Player* t, bool killWindow, RogueTree tree)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t))
            return false;
        uint8 cp = bot->GetComboPoints(t);
        uint32 energy = bot->GetPower(POWER_ENERGY);
        int32 stun = StunLeft(t);
        bool inMelee = bot->IsWithinMeleeRange(t);
        uint32 kidney = Rank(c, RG_KIDNEY);
        bool kidneyUp = kidney && !OnCd(bot, kidney) && !PhysImmune(t) && BtPvp::DrAllows(t, kidney);
        // rogue.owner bit 8: no Kidney chain (and no points / energy held for one) outside a kill window
        bool const kidneyHold = (RogueOwner(c) & RGO_KIDNEY_HOLD) && !RogueKidneyWindow(c, t, killWindow);
        if (kidneyHold)
            kidneyUp = false;
        // rogue.owner bit 4: Envenom before Slice and Dice. The owner cast 4.0 Envenoms and 0.8 Slice and Dice per match
        // (58% / 11% of his finishers), the bot 2.9 / 3.3 (27% / 30%); the PvP premade has no Cut to the Chase, so every
        // Slice and Dice is a finisher that does no damage
        bool const envFirst = (RogueOwner(c) & RGO_ENVENOM_FIRST) && tree == RogueTree::Assa && HasDeadlyPoison(bot, t);

        // Shadow Dance: stealth openers out of stealth
        if (bot->HasAura(RG_DANCE))
        {
            if (stun < 300 && !Controlled(t) && BtPvp::DrAllows(t, RG_CHEAP) && Cast(c, t, RG_CHEAP, "cheap shot (dance)"))
                return true;
            if (RogueDagger(bot, BASE_ATTACK) && t->isInBack(bot) && Cast(c, t, RG_AMBUSH, "ambush (dance)"))
                return true;
            if (RogueDagger(bot, BASE_ATTACK) && stun > 800 && !t->isInBack(bot) && !Rooted(bot))
            {
                float x, y, z;
                BehindPoint(t, x, y, z);
                MoveTo(c, x, y, z, "behind (ambush)");
                return false;
            }
        }

        // stun lock: Kidney as the current stun runs out
        int needCp = int(Pm(c, killWindow ? PRM_ROGUE_KIDNEY_CP_KW : PRM_ROGUE_KIDNEY_CP));
        if (kidneyUp && stun < int32(Pm(c, PRM_ROGUE_KIDNEY_STUN_MS)) && !Controlled(t) && cp >= needCp && Cast(c, t, RG_KIDNEY, "kidney shot"))
            return true;

        // finishers
        bool finish = cp >= int(Pm(c, PRM_ROGUE_FINISH_CP)) || (cp >= 2 && Hp(t) < Pm(c, PRM_ROGUE_FINISH_EXEC_HP)) || (cp >= 3 && killWindow && !kidneyUp);
        // hold points for Kidney when it comes back soon and the target is not stunned (stun lock beats damage)
        if (finish && cp >= 4 && !killWindow && !kidneyHold && kidney && BtPvp::DrAllows(t, kidney) &&
            bot->GetSpellCooldownDelay(kidney) < uint32(Pm(c, PRM_ROGUE_KIDNEY_HOLD_MS)) &&
            stun == 0 && Hp(t) > Pm(c, PRM_ROGUE_KIDNEY_HOLD_TGT_HP))
            finish = false;
        // ml6: the opener stun still runs and Kidney waits for its end: keep the points for it (ml2 vs Arms: Cheap Shot ->
        // Backstab -> Eviscerate at 5 points inside the Cheap Shot, the Kidney chain never happened)
        if (kidneyUp && stun > 0 && cp >= needCp && Hp(t) > 20.0f)
        {
            if (cp >= 5)
                return false;  // capped: nothing to build, pool energy for Kidney + the next strikes
            finish = false;
        }
        if (finish)
        {
            // rogue.fable bit 16: not here - ahead of Slice and Dice / Rupture the guaranteed crit went to the next
            // Mutilate (replays: Cold Blood 12.65 s, Slice and Dice 14.08 s); see below
            bool coldLate = (RogueBits(c) & RGF_COLD_BLOOD) != 0;
            if (!coldLate && (killWindow || cp >= 5))
                Cast(c, bot, RG_COLDBLOOD, "cold blood");
            // rogue.fable bit 64: Hunger for Blood (+15% damage, needs our bleed on the target) ran in 0.14-0.31 duels of
            // a 27 s fight vs Arms: its Rupture came third, after Slice and Dice and the Kidney (0.05 Ruptures per duel).
            // The first free finisher is the Rupture, Slice and Dice follows.
            if ((RogueBits(c) & RGF_RUPTURE_FIRST) && tree == RogueTree::Assa && Rank(c, RG_HFB) && !bot->HasAura(RG_HFB_BUFF) &&
                Hp(t) > 40.0f && !HasOwnBleed(bot, t) && Cast(c, t, RG_RUPTURE, "rupture (hunger for blood, first)"))
                return true;
            // Slice and Dice first when it is down and the target is not about to die (Combat / Assassination)
            uint32 snd = Rank(c, RG_SND);
            if (snd && !envFirst && !bot->HasAura(snd) && Hp(t) > Pm(c, PRM_ROGUE_SND_MIN_TGT_HP) && Cast(c, t, RG_SND, "slice and dice"))
                return true;
            if (tree == RogueTree::Assa && Hp(t) > 40.0f && !HasOwnBleed(bot, t) && Rank(c, RG_HFB) &&
                Cast(c, t, RG_RUPTURE, "rupture (hunger for blood)"))
                return true;
            // rogue.fable bit 16: Cold Blood right before the damage finisher it is for (in reach, energy there)
            if (coldLate && (killWindow || cp >= 5) && inMelee && energy >= 35)
                Cast(c, bot, RG_COLDBLOOD, "cold blood (finisher)");
            if (tree == RogueTree::Assa && HasDeadlyPoison(bot, t) && Cast(c, t, RG_ENVENOM, "envenom"))
                return true;
            if (Cast(c, t, RG_EVISC, "eviscerate"))
                return true;
            // not enough energy: pool for the finisher
            if (energy < 35)
                return false;
        }
        // Slice and Dice at 2 points on a fresh fight (Combat)
        uint32 snd = Rank(c, RG_SND);
        if (tree != RogueTree::Assa && snd && cp >= int(Pm(c, PRM_ROGUE_SND_EARLY_CP)) && !bot->HasAura(snd) && stun == 0 && Hp(t) > 50.0f &&
            Cast(c, t, RG_SND, "slice and dice (early)"))
            return true;
        if (!inMelee)
            return false;
        // energy pool: target stunned, Kidney waiting and we have the points
        if (stun > 0 && kidneyUp && cp >= needCp && energy < 25 + 40)
            return false;
        // rogue.fable bit 2: the same with the clock - a strike now must leave the 25 energy of the Kidney at the end of
        // the stun (10 energy per second counted). A 2.8 s Cheap Shot on a priest / paladin (stun duration talents) took
        // two Mutilates and the Kidney came 0.4 s late: only 37% of the chains closed within 0.3 s (Arms: 90%), Power
        // Word: Shield / an instant heal went out in the gap.
        if ((RogueBits(c) & RGF_KIDNEY_ENERGY) && stun > 0 && kidneyUp && cp >= needCp && Hp(t) > 20.0f)
        {
            uint32 gen = Rank(c, RG_SS);
            if (tree == RogueTree::Assa && RogueDagger(bot, OFF_ATTACK) && RogueDagger(bot, BASE_ATTACK) && Rank(c, RG_MUTILATE))
                gen = Rank(c, RG_MUTILATE);
            else if (tree == RogueTree::Sub && Rank(c, RG_HEMO))
                gen = Rank(c, RG_HEMO);
            SpellInfo const* gsi = gen ? sSpellMgr->GetSpellInfo(gen) : nullptr;
            int32 cost = gsi ? gsi->CalcPowerCost(bot, gsi->GetSchoolMask()) : 45;
            if (int32(energy) - cost + stun / 100 < 25 + 5)
                return false;
        }
        // ml3 Sub: pool to 50 for Shadow Dance -> Cheap Shot when the opening stun DR is free and the target is not
        // stunned (the cast itself sits in the tricks hook)
        uint32 dance = Rank(c, RG_DANCE);
        if (tree == RogueTree::Sub && dance && !OnCd(bot, dance) && energy < uint32(Pm(c, PRM_ROGUE_DANCE_ENERGY)) && stun == 0 && !Controlled(t) &&
            BtPvp::DrAllows(t, RG_CHEAP) && Hp(t) > 20.0f)
            return false;
        Cast(c, t, RG_RIPOSTE, "riposte");
        // generators
        bool behind = t->isInBack(bot);
        bool dagger = RogueDagger(bot, BASE_ATTACK);
        switch (tree)
        {
            case RogueTree::Assa:
                if (RogueDagger(bot, OFF_ATTACK) && dagger && Rank(c, RG_MUTILATE))
                {
                    if (Cast(c, t, RG_MUTILATE, "mutilate"))
                        return true;
                    // mv3: pool for Mutilate (60 energy, 2-3 points) - no Sinister Strike at 45-59 energy (mv3 Assa vs
                    // Arms world: 145 Sinister Strikes vs 40 Mutilates in the lost rounds)
                    return false;
                }
                break;
            case RogueTree::Sub:
            {
                if (behind && dagger && Cast(c, t, RG_BACKSTAB, "backstab"))
                    return true;
                if (MeleeOn(c, bot, 6.0f) && Cast(c, t, RG_GHOSTLY, "ghostly strike"))
                    return true;
                uint32 hemo = Rank(c, RG_HEMO);
                if (hemo && Cast(c, t, RG_HEMO, "hemorrhage"))
                    return true;
                break;
            }
            default:
                break;
        }
        if (Cast(c, t, RG_SS, "sinister strike"))
            return true;
        return false;
    }

    bool RogueAssaRotation(Ctx& c, Player* t, bool kw) { return RogueRotationT(c, t, kw, RogueTree::Assa); }
    bool RogueCombatRotation(Ctx& c, Player* t, bool kw) { return RogueRotationT(c, t, kw, RogueTree::Combat); }
    bool RogueSubRotation(Ctx& c, Player* t, bool kw) { return RogueRotationT(c, t, kw, RogueTree::Sub); }
    bool RogueAssaMaintain(Ctx& c, Player* t) { return RogueMaintainT(c, t, RogueTree::Assa); }
    bool RogueCombatMaintain(Ctx& c, Player* t) { return RogueMaintainT(c, t, RogueTree::Combat); }
    bool RogueSubMaintain(Ctx& c, Player* t) { return RogueMaintainT(c, t, RogueTree::Sub); }
    bool RogueAssaTricks(Ctx& c, Player* t, bool kw) { return RogueTricksT(c, t, kw, RogueTree::Assa); }
    bool RogueCombatTricks(Ctx& c, Player* t, bool kw) { return RogueTricksT(c, t, kw, RogueTree::Combat); }
    bool RogueSubTricks(Ctx& c, Player* t, bool kw) { return RogueTricksT(c, t, kw, RogueTree::Sub); }

    MeleeSpec const SPEC_ROGUE_ASSA = {&KIT_ROGUE, &RogueAssaRotation, &RogueAssaMaintain, &RogueAssaTricks};
    MeleeSpec const SPEC_ROGUE_COMBAT = {&KIT_ROGUE, &RogueCombatRotation, &RogueCombatMaintain, &RogueCombatTricks};
    MeleeSpec const SPEC_ROGUE_SUB = {&KIT_ROGUE, &RogueSubRotation, &RogueSubMaintain, &RogueSubTricks};
}  // namespace BrainImpl
