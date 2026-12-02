/*
 * mod-bot-tactics - PvP brain: Shadow priest = RANGED role + KIT_SHADOW + these hooks.
 * Dots (Vampiric Touch, Devouring Plague, SW:Pain), Mind Blast, Mind Flay as the kite (its slow holds the melee off
 * while we channel), SW:Death execute / on the move, Psychic Scream + Psychic Horror on melee, Silence (layer
 * interrupt reflex), Dispersion, PW:Shield, Fear Ward, Shadowfiend, Dispel Magic. Cast gate: MageCastOk (a cast only
 * when it can finish); CasterInFlight (shared with the other caster specs) holds or cancels a cast in flight.
 */

namespace BrainImpl
{
    enum : uint32
    {
        S_FLAY = 15407, S_VT = 34914, S_DP = 2944, S_SWD = 32379, S_SILENCE = 15487, S_HORROR = 64044,
        S_DISPERSION = 47585, S_FORM = 15473, S_VE = 15286, S_FADE = 586
    };

    // ------------------------------------------------------------------------------------------------
    // shadow.fable (Shadow R1, bits; 0 = the rules before). Found in the owner's duels vs the bot Alentine (rogue, 2 of 2
    // lost by the bot with 3369 and 948 damage done and 89% / 71% mana left) and in the bench cells
    // (E:\WoW\build\FABLE_SPRIEST_R1.md):
    //   SF_STAND    a melee we cannot leave (we are snared / rooted, or it is not slower than us): no kite - stand, face
    //               it and cast the whole rotation (vs rogue: 29 kite moves and 0.07 Mind Flay / 0.07 Vampiric Touch per
    //               duel; rooted, the layer swung the staff). A target inside 6 yd is no dead zone either (a priest has
    //               no minimum range: the 3 s of our Psychic Horror went into a step back).
    //   SF_NOWASTE  nothing into Cloak of Shadows / Anti-Magic Shell / Spell Reflection (4 of 6 Devouring Plagues in the
    //               owner's duels went into the Cloak)
    //   SF_SHIELD   PW:Shield before the hits, not after them: attacked at any HP, a melee coming at us, a stealthed
    //               opponent we wait for (the owner opened on a priest whose shield had run out 24 s earlier)
    //   SF_DISP     Dispersion inside a stun (it is usable there) with a melee on us below 70% - before the medallion; and
    //               silenced below 50%. The owner's second duel: Cheap Shot + Kidney Shot took the bot from 95% to 10%,
    //               Dispersion came after the stun (bench vs rogue: 28% of the fight stunned, Dispersion at 25% HP).
    //   SF_BAIT     every cast of ours is Shadow, so one Kick / Counterspell shuts the whole kit (vs Frost mage: 1.33 of 3.1
    //               Vampiric Touch casts per duel cut, each an 8 s Shadow lock; under a rogue the ready Kick stops every
    //               cast). A Holy fake cast first - Mass Dispel at the kicker, stopped after ~0.9 s: a kick into it locks
    //               Holy (PW:Shield, dispels) and leaves Shadow free; no kick -> the next 5 s are cast through.
    //   SF_MASSDISPEL  Mass Dispel on Divine Shield / Ice Block (the kit lists it, the ranged layer never cast it)
    // ------------------------------------------------------------------------------------------------
    enum : uint32
    {
        SF_STAND = 1, SF_NOWASTE = 2, SF_SHIELD = 4, SF_DISP = 8, SF_BAIT = 16, SF_MASSDISPEL = 32,
        SF_GUARD = 64, SF_PEELRUN = 128, SF_KILLCC = 256, SF_CASTMORE = 512,
        SF_DISPCC = 1024, SF_ALLYSHIELD = 2048  // SF_DISP also inside a fear / horror / disorient when Dispersion allows it (Astra review 2026-11-28)
    };

    inline bool ShadowFv(Ctx& c, uint32 bit) { return (uint32(Pm(c, PRM_SHADOW_FABLE)) & bit) != 0; }

    struct ShadowMem
    {
        bool standing = false;  // SF_STAND: for the one "stand" line in the replay
        uint32 offDispelMs = 0; // team.dispel_lean: last offensive Dispel Magic
        uint32 baitMs = 0;      // SF_BAIT: start of the last fake cast (0 = none / a real Mass Dispel)
        uint32 baitStopMs = 0;  // ... it is stopped this long after its start
        uint32 freeUntil = 0;   // ... un-kicked fake: casts under the melee go through until then
    };
    std::mutex g_shadowLock;
    std::unordered_map<uint64, ShadowMem> g_shadowMem;

    ShadowMem& ShadowOf(Ctx& c)
    {
        std::lock_guard<std::mutex> lock(g_shadowLock);
        return g_shadowMem[c.bot->GetGUID().GetRawValue()];
    }

    // Offensive Dispel Magic worth the GCD. team.dispel_lean: the lean buff list (no Earth Shield / Sacred Shield /
    // Nature's Swiftness, plus Bloodlust / Heroism) and at most one per 8 s unless a burst / protection buff is up.
    bool ShadowDispelOk(Ctx& c, Unit* e)
    {
        if (!(Pm(c, PRM_TEAM_DISPEL_LEAN) > 0.5f))
            return StealWorth(e, false, DispMust(c));
        if (!StealWorth(e, true, DispMust(c)))
            return false;
        if (c.now - ShadowOf(c).offDispelMs >= 8000)
            return true;
        // (team.dispel_must: Pain Suppression / PW:Shield are not held by the 8 s limit either)
        for (uint32 f : {31884u, 1022u, 2825u, 32182u, DispMust(c) ? 33206u : 31884u, DispMust(c) ? 17u : 31884u})  // Avenging Wrath, Hand of Protection, Bloodlust, Heroism
            for (auto const& kv : e->GetAppliedAuras())
                if (sSpellMgr->GetFirstSpellInChain(kv.first) == f)
                    return true;
        return false;
    }

    // set while the rotation runs for a priest that stands under a melee on purpose (SF_STAND)
    thread_local bool g_shadowStand = false;

    Kit MakeShadowKit()
    {
        Kit k;
        k.interrupt[0] = S_SILENCE;
        k.ccHealer[0] = S_HORROR;
        k.ccShort = S_HORROR;
        k.immunityBreak = P_MASSDISPEL;
        return k;
    }
    Kit const KIT_SHADOW = MakeShadowKit();

    // SF_STAND: the kite gains nothing - the melee on us is in reach and we cannot open a gap (Mind Flay is our only snare
    // and it needs the channel), or the target stands inside the layer's 6 yd "dead zone"
    bool ShadowStand(Ctx& c, Player* tgt, Player* onMe)
    {
        if (!ShadowFv(c, SF_STAND))
            return false;
        Player* bot = c.bot;
        if (onMe)
        {
            if (PhysImmune(onMe))
                return false;
            return Slowed(bot) || (!Rooted(onMe) && onMe->GetSpeedRate(MOVE_RUN) >= bot->GetSpeedRate(MOVE_RUN) - 0.01f);
        }
        return tgt && Dist(bot, tgt) < 6.0f;
    }

    // SF_CASTMORE (SPRIEST_R2 round 6): MageCastOk lets a cast start only when no free enemy melee can reach us before it
    // ends - any melee, also one that is busy with our warlock. In 3v3 there is always one: the priest landed 0.9 Mind
    // Flay per minute and almost no Vampiric Touch / Mind Blast, 6.3 SW:Pain + 5.3 Devouring Plague (instants only).
    // Here only a melee that is on us (victim / target) and can reach us in the cast time holds the cast; a ready
    // interrupt that reaches us still does.
    bool ShadowFreeCast(Ctx& c, uint32 castMs)
    {
        if (KickThreat(c, castMs + 200) && !KickRespectAllows(c))
            return false;
        Player* bot = c.bot;
        float const castSec = float(castMs) / 1000.0f;
        for (Player* e : c.enemies)
            if (IsMeleeP(e) && !Controlled(e) && !InBreakableCc(e) && !Rooted(e) &&
                (e->GetVictim() == bot || e->GetTarget() == bot->GetGUID()) &&
                Dist(bot, e) < 5.0f + e->GetSpeed(MOVE_RUN) * castSec)
                return false;
        return true;
    }

    // a cast of castMs may start: standing under the melee only its ready kick stops it
    bool ShadowCastOk(Ctx& c, uint32 castMs)
    {
        if (!g_shadowStand && ShadowFv(c, SF_CASTMORE))
            return ShadowFreeCast(c, castMs);
        if (!g_shadowStand)
            return MageCastOk(c, castMs);
        return c.now < ShadowOf(c).freeUntil || !KickThreat(c, castMs + 200);
    }

    // a cast-time spell when it can finish (LockCast; standing under a melee we do not walk for range)
    bool ShadowCast(Ctx& c, Unit* t, uint32 first, char const* what)
    {
        if (!g_shadowStand && ShadowFv(c, SF_CASTMORE))
        {
            if (!Rank(c, first) || !Ready(c, Rank(c, first)) || !ShadowFreeCast(c, CastMsOf(c, first)))
                return false;
            if (MageToRange(c, t, first))
                return true;
            return Cast(c, t, first, what);
        }
        if (!g_shadowStand)
            return LockCast(c, t, first, what);
        if (!Rank(c, first) || !Ready(c, Rank(c, first)) || !ShadowCastOk(c, CastMsOf(c, first)))
            return false;
        return Cast(c, t, first, what);
    }

    // SF_STAND, a cast / channel in flight while we stand under the melee: 1 = keep it going, 0 = go on with the tick
    // (CasterInFlight would drop every cast "because the melee arrives")
    int ShadowStandInFlight(Ctx& c, float hp)
    {
        Player* bot = c.bot;
        bool const freeWin = c.now < ShadowOf(c).freeUntil;  // SF_BAIT: the fake drew no kick - cast through
        if (Spell* cs = CastingNow(bot))
        {
            int32 left = cs->GetCastTimeRemaining();
            if (!freeWin && left > 200 && KickThreat(c, uint32(left)))
            {
                bot->InterruptSpell(CURRENT_GENERIC_SPELL);
                Act(c, "cancel cast (interrupt threat)");
                return 0;
            }
            return 1;
        }
        if (bot->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
        {
            // Mind Flay is clipped for a defensive: Dispersion when low, PW:Shield the moment Weakened Soul is gone
            uint32 const sh = Rank(c, P_SHIELD);
            bool const urgent = (hp < 28.0f && Ready(c, Rank(c, S_DISPERSION))) ||
                                (sh && !bot->HasAura(P_WEAKSOUL) && !bot->HasAura(sh) && Ready(c, sh));
            if (urgent || (!freeWin && KickThreat(c, 600)))
            {
                bot->InterruptSpell(CURRENT_CHANNELED_SPELL);
                Act(c, urgent ? "clip channel (defensive)" : "cancel channel (threat)");
                return 0;
            }
            return 1;
        }
        return 0;
    }

    // SF_SHIELD: an opponent in stealth that has not opened yet (seen before, or the duel opponent)
    bool ShadowStealthNear(Ctx& c)
    {
        for (Ctx::Ghost const& g : c.hidden)
            if (g.age <= 15000 && g.p->IsAlive() && g.p->HasStealthAura())
                return true;
        Player* bot = c.bot;
        return bot->duel && bot->duel->Opponent && bot->duel->Opponent->IsAlive() && bot->duel->Opponent->HasStealthAura();
    }

    // SF_BAIT: the fake cast. Standing under a melee: its kick is ready (once per kick cooldown). At range: a mage with
    // Counterspell ready (Silence / Silencing Shot silence every school - nothing to gain from a Holy fake there).
    bool ShadowBait(Ctx& c)
    {
        if (!ShadowFv(c, SF_BAIT) || !Rank(c, P_MASSDISPEL))
            return false;
        Player* bot = c.bot;
        ShadowMem& m = ShadowOf(c);
        if (c.now < m.freeUntil || bot->HasAuraType(SPELL_AURA_MOD_SILENCE))
            return false;
        Player* k = nullptr;
        uint32 gap = 9000;
        if (g_shadowStand)
            k = KickThreat(c, 1700);
        else if (MeleeEta(c) > 2.0f)
        {
            gap = 12000;
            for (Player* e : c.enemies)
                if (!Controlled(e) && e->HasSpell(2139) && e->GetSpellCooldownDelay(2139) == 0 && Dist(bot, e) <= 29.0f &&
                    Los(bot, e))
                    k = e;
        }
        if (!k || (m.baitMs && c.now - m.baitMs < gap))
            return false;
        if (!CastAt(c, k, P_MASSDISPEL, "bait cast (fake mass dispel)"))
            return false;
        m.baitMs = c.now ? c.now : 1;
        m.baitStopMs = 800 + c.now % 300;
        return true;
    }

    // SF_BAIT, our fake cast in flight: true = keep it going this tick. Stopped before it ends (no mana spent); a kick
    // that came has put the kicker's interrupt on cooldown, one that did not come opens the cast-through window.
    bool ShadowBaitInFlight(Ctx& c)
    {
        if (!ShadowFv(c, SF_BAIT))
            return false;
        Player* bot = c.bot;
        Spell* cs = CastingNow(bot);
        if (!cs || cs->GetSpellInfo()->Id != Rank(c, P_MASSDISPEL))
            return false;
        ShadowMem& m = ShadowOf(c);
        if (!m.baitMs || c.now - m.baitMs > 3000)
            return false;  // a real Mass Dispel
        if (c.now - m.baitMs < m.baitStopMs)
            return true;
        bot->InterruptSpell(CURRENT_GENERIC_SPELL);
        m.freeUntil = c.now + 5000;
        Act(c, "fake cast: stop (no interrupt came)");
        return false;
    }

    // SF_DISP: called for a hard-controlled bot (BrainImpl.h Hook, before the trinket). true = Dispersion went out.
    bool ShadowWhileControlled(Ctx& c)
    {
        Player* bot = c.bot;
        if (bot->getClass() != CLASS_PRIEST || c.s->tab != 2 || !ShadowFv(c, SF_DISP) || HardCcLeft(bot) < 1500 ||
            Hp(bot) >= 70.0f)
            return false;
        uint32 const id = Rank(c, S_DISPERSION);
        SpellInfo const* si = id ? sSpellMgr->GetSpellInfo(id) : nullptr;
        if (!si || bot->HasAura(id))
            return false;
        // the CC we are in must allow the cast (the core's own check, Spell::CheckCasterAuras); SF_DISPCC adds fear / horror
        // and disorient to the stun
        bool const stun = bot->HasAuraType(SPELL_AURA_MOD_STUN);
        bool const fear = bot->HasAuraType(SPELL_AURA_MOD_FEAR);
        bool const conf = bot->HasAuraType(SPELL_AURA_MOD_CONFUSE);
        bool ok = stun && si->HasAttribute(SPELL_ATTR5_ALLOW_WHILE_STUNNED);
        if (ShadowFv(c, SF_DISPCC) && !stun)
            ok = (fear && si->HasAttribute(SPELL_ATTR5_ALLOW_WHILE_FLEEING)) || (conf && si->HasAttribute(SPELL_ATTR5_ALLOW_WHILE_CONFUSED));
        if (!ok)
            return false;
        if (!MeleeOn(c, bot, 8.0f) && AttackersOf(c, bot) == 0)
            return false;
        return Cast(c, bot, S_DISPERSION, stun ? "dispersion (stunned)" : "dispersion (feared / disoriented)", true);
    }

    bool ShadowRotation(Ctx& c, Unit* t, float mana, bool moving);

    bool ShadowMaintain(Ctx& c, Player* tgt, Player* onMe, float mana)
    {
        Player* bot = c.bot;
        float hp = Hp(bot);
        int attackers = AttackersOf(c, bot);
        bool attacked = attackers > 0 || onMe;
        bool const stand = ShadowStand(c, tgt, onMe);
        if (ShadowBaitInFlight(c))
            return true;
        // shadow.pot_mana (owner 2026-12-02, parena_143252: Pure went 100% -> 7% mana in 92 s and never drank; Shadow had
        // no potion rule, Disc has disc.arena_pot): a mana potion in an arena fight below this own mana %, own HP above
        // 40%, not controlled, not while casting (DiscManaItem: instant potions, arena-banned items skipped)
        if (bot->InArena() && bot->IsInCombat() && mana < Pm(c, PRM_SHADOW_POT_MANA) && hp > 40.0f && !Controlled(bot) &&
            !CastingNow(bot) && !bot->GetCurrentSpell(CURRENT_CHANNELED_SPELL) && c.now - c.s->lastPotionTryMs >= 2000)
        {
            c.s->lastPotionTryMs = c.now;
            uint32 sp = 0;
            if (Item* it = DiscManaItem(bot, false, sp))
                if (bot->CastSpell(bot, sp, false, it) == SPELL_CAST_OK)
                {
                    Act(c, "mana potion (shadow)");
                    return true;
                }
        }
        // SF_CASTMORE: a cast / channel in flight is kept unless an interrupt or a melee that is on us gets there first
        // (CasterInFlight cancelled it for any melee coming near)
        if (!stand && ShadowFv(c, SF_CASTMORE))
        {
            Spell* cs = CastingNow(bot);
            Spell* ch = bot->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
            if (cs || ch)
            {
                uint32 const left = cs ? uint32(std::max<int32>(0, cs->GetCastTimeRemaining())) : 600u;
                if (left > 200 && !ShadowFreeCast(c, left))
                {
                    bot->InterruptSpell(cs ? CURRENT_GENERIC_SPELL : CURRENT_CHANNELED_SPELL);
                    Act(c, "cancel cast (threat on us)");
                }
                else
                    return true;
            }
        }
        else if (stand ? ShadowStandInFlight(c, hp) != 0 : CasterInFlight(c, 0) != 0)
            return true;
        RacialSustain(c, attacked);
        // shadow.fade (Fable review 2026-11-28; Improved Shadowform 47569 / 47570: Fade removes snares and roots): a melee on
        // us while we are snared or rooted -> Fade, then the kite / the cast goes on
        // (q19: 0 casts in 64 matches; suspect: the cast in flight blocked it, Cast() without allowInterruptOwn - it now cuts
        // the Mind Flay. Once per 10 s the reason it still fails goes to the server log, for the bench)
        if (Pm(c, PRM_SHADOW_FADE) > 0.5f && onMe && (Slowed(bot) || Rooted(bot)))
        {
            bool const tal = bot->HasAura(47569) || bot->HasAura(47570) || bot->HasTalent(47569, bot->GetActiveSpec()) ||
                             bot->HasTalent(47570, bot->GetActiveSpec());  // (HasSpell is false for this talent on the bench: 337 fails)
            if (tal && Cast(c, bot, S_FADE, "fade (snare off)", true))
                return true;
            thread_local std::unordered_map<uint64, uint32> fadeLog;
            uint32& fl = fadeLog[bot->GetGUID().GetRawValue()];
            if (!fl || c.now - fl > 10000)
            {
                fl = c.now;
                uint32 const r = Rank(c, S_FADE);
                LOG_INFO("module", "[Brain] fade fail {}: talent {} rank {} ready {} casting {} gcd {}", bot->GetName(), tal, r,
                         r && Ready(c, r), Casting(bot), r ? bot->GetGlobalCooldownMgr().HasGlobalCooldown(sSpellMgr->GetSpellInfo(r)) : false);
            }
        }
        // Dispersion: low, or out of mana with nothing else to do
        if ((hp < Pm(c, PRM_SHADOW_DISP_HP) && attacked) || (mana < 8.0f && !onMe))
            if (Cast(c, bot, S_DISPERSION, hp < Pm(c, PRM_SHADOW_DISP_HP) ? "dispersion (low)" : "dispersion (mana)"))
                return true;
        // SF_DISP: silenced under attack - nothing else can go out, Dispersion can
        if (ShadowFv(c, SF_DISP) && attacked && hp < 50.0f && bot->HasAuraType(SPELL_AURA_MOD_SILENCE) &&
            Cast(c, bot, S_DISPERSION, "dispersion (silenced)"))
            return true;
        if (bot->HasAura(S_DISPERSION))
            return true;
        // Psychic Scream: free melee next to us (no DoT of ours on it unless we are low)
        int screamN = 0;
        for (Player* e : c.enemies)
            if (IsMeleeP(e) && !Controlled(e) && !FearImmune(e) && !InBreakableCc(e) && Dist(bot, e) <= 7.5f &&
                BtPvp::DrAllows(e, Rank(c, P_SCREAM)))
                ++screamN;
        if (screamN && (hp < 85.0f || screamN >= 2) && Cast(c, bot, P_SCREAM, "psychic scream"))
            return true;
        // Psychic Horror on the melee on us (Scream down / it is fear-immune)
        if (onMe && !Controlled(onMe) && !InBreakableCc(onMe) && hp < LongPeelLine(c, 75.0f) && BtPvp::DrAllows(onMe, Rank(c, S_HORROR)) &&
            !(ShadowFv(c, SF_NOWASTE) && MageSpellWall(onMe)) && Cast(c, onMe, S_HORROR, "psychic horror (self-peel)"))
            return true;
        // PW:Shield while attacked
        if (ShadowFv(c, SF_SHIELD))
        {
            // before the hits: at any HP once something is on us or comes for us, and while we wait for a stealth opener
            bool want = attacked;
            char const* why = "pw:shield self";
            if (!want)
                for (Player* e : c.enemies)
                    if (IsMeleeP(e) && !Controlled(e) && Dist(bot, e) <= 20.0f &&
                        (e->GetVictim() == bot || e->GetTarget() == bot->GetGUID()))
                    {
                        want = true;
                        why = "pw:shield self (melee coming)";
                    }
            if (!want && mana > 30.0f && ShadowStealthNear(c))
            {
                want = true;
                why = "pw:shield self (stealth opener)";
            }
            uint32 const sh = Rank(c, P_SHIELD);
            if (want && sh && !bot->HasAura(sh) && !bot->HasAura(P_WEAKSOUL) && Cast(c, bot, P_SHIELD, why))
                return true;
        }
        else if (attacked && hp < 95.0f && !bot->HasAura(P_WEAKSOUL) && Cast(c, bot, P_SHIELD, "pw:shield self"))
            return true;
        // SF_GUARD (SPRIEST_R2): a teammate under a melee / low gets our PW:Shield (healer first), the melee on our healer
        // Psychic Horror; no offensive dispel while that lasts. (3v3 Aff+SP+RSham vs warrior+UH+HPal: the Resto shaman
        // died at 32 s on average, 12 s from the first hit, the priest shielded her 0 times and dispelled the DK twice.)
        // SF_ALLYSHIELD (Fable 2026-11-30: 0.0-0.5 PW:Shields per match on a teammate below 50% for 9-18 s): the shield
        // part of SF_GUARD alone - a teammate under attack below 70% (our healer under a melee at any HP) gets PW:Shield
        if (ShadowFv(c, SF_ALLYSHIELD) && !ShadowFv(c, SF_GUARD) && mana > 15.0f)
        {
            uint32 const sh = Rank(c, P_SHIELD);
            Player* best = nullptr;
            for (Player* a : c.allies)
            {
                if (!sh || a == bot || !a->IsAlive() || Dist(bot, a) > 40.0f || !Los(bot, a) || a->HasAura(P_WEAKSOUL) || a->HasAura(sh))
                    continue;
                Player* m = MeleeOn(c, a, 6.0f);
                bool const hit = (m && (m->GetVictim() == a || m->GetTarget() == a->GetGUID())) || AttackersOf(c, a) >= 1;
                if (!hit || !(Hp(a) < Pm(c, PRM_SHADOW_ALLYSHIELD_HP) || (IsHealerP(a) && m)))
                    continue;
                if (!best || Hp(a) < Hp(best))
                    best = a;
            }
            if (best && Cast(c, best, P_SHIELD, "pw:shield (teammate under attack)"))
                return true;
        }
        bool guardPress = false;
        if (ShadowFv(c, SF_GUARD))
        {
            Player* best = nullptr;
            float bestScore = -1.0f;
            for (Player* a : c.allies)
            {
                if (a == bot || !a->IsAlive() || Dist(bot, a) > 40.0f || !Los(bot, a))
                    continue;
                Player* m = MeleeOn(c, a, 6.0f);
                bool const press = (m && (m->GetVictim() == a || m->GetTarget() == a->GetGUID())) || AttackersOf(c, a) >= 2 ||
                                   Hp(a) < 60.0f;
                if (!press)
                    continue;
                float const score = (IsHealerP(a) ? 100.0f : 0.0f) + (100.0f - Hp(a));
                if (score > bestScore)
                {
                    best = a;
                    bestScore = score;
                }
            }
            if (best)
            {
                guardPress = true;
                uint32 const sh = Rank(c, P_SHIELD);
                if (sh && mana > 15.0f && !best->HasAura(P_WEAKSOUL) && !best->HasAura(sh) &&
                    Cast(c, best, P_SHIELD, "pw:shield (ally under attack)"))
                    return true;
                // (the healer under 2+ enemies went from 50% to dead in 2.6 s: the peel cannot wait for 75%)
                if (IsHealerP(best) && (Hp(best) < 75.0f || AttackersOf(c, best) >= 2))
                    if (Player* m = MeleeOn(c, best, 6.0f))
                        if (!Controlled(m) && !InBreakableCc(m) && !PhysImmune(m) && Dist(bot, m) < 30.0f && Los(bot, m) &&
                            BtPvp::DrAllows(m, Rank(c, S_HORROR)) && !(ShadowFv(c, SF_NOWASTE) && MageSpellWall(m)) &&
                            Cast(c, m, S_HORROR, "psychic horror (peel our healer)"))
                            return true;
            }
        }
        // SF_PEELRUN (SPRIEST_R2 round 3): our healer trained by a melee - walk into Psychic Scream reach of that melee
        // and Scream it off (vs warrior + UH + HPal the shaman died first 27 of 32 times with the priest 20-40 yd away
        // from her 71% of the time, out of Scream reach)
        if (ShadowFv(c, SF_PEELRUN) && !onMe)
        {
            Player* heal = nullptr;
            for (Player* a : c.allies)
                if (a != bot && a->IsAlive() && IsHealerP(a))
                    heal = a;
            uint32 const scream = Rank(c, P_SCREAM);
            if (heal && scream && Ready(c, scream))
                if (Player* m = MeleeOn(c, heal, 6.0f))
                    if ((m->GetVictim() == heal || m->GetTarget() == heal->GetGUID()) &&
                        (Hp(heal) < 80.0f || AttackersOf(c, heal) >= 2) && !FearImmune(m) && !Controlled(m) &&
                        !InBreakableCc(m) && BtPvp::DrAllows(m, scream))
                    {
                        float const d = Dist(bot, m);
                        if (d <= 7.5f)
                        {
                            if (Cast(c, bot, P_SCREAM, "psychic scream (peel our healer)"))
                                return true;
                        }
                        else if (d < 25.0f && !Rooted(bot) && Los(bot, m))
                        {
                            MoveTo(c, m->GetPositionX(), m->GetPositionY(), m->GetPositionZ(),
                                   "move to scream (peel our healer)");
                            return true;
                        }
                    }
        }
        if (onMe && onMe->getClass() == CLASS_WARRIOR && Rank(c, P_FEARWARD) && !bot->HasAura(Rank(c, P_FEARWARD)) &&
            Cast(c, bot, P_FEARWARD, "fear ward self"))
            return true;
        // SF_KILLCC (SPRIEST_R2 round 5): the kill window is ANY enemy DPS below 40%, not only our own target (the
        // priest spreads DoTs; the old rule fired 0.03-0.06 times per 3v3 match). Psychic Horror the enemy healer, and
        // with Horror down Silence it (5 s, it cannot cast the save). Every defensive priest rule measured worse in
        // rounds 3-4 (guard 13-83, peel run 18-76 vs base 22-72 / 24-70): Shadowplay wins on pressure.
        if (ShadowFv(c, SF_KILLCC) && c.enemies.size() >= 2)
        {
            Player* low = nullptr;
            for (Player* e : c.enemies)
                if (!IsHealerP(e) && Hp(e) < 40.0f && !DamageImmune(e))
                    low = e;
            if (low)
                for (Player* e : c.enemies)
                    if (e != low && IsHealerP(e) && !InBreakableCc(e) && !Controlled(e) && !DamageImmune(e) &&
                        Dist(bot, e) < 30.0f && Los(bot, e))
                    {
                        if (BtPvp::DrAllows(e, Rank(c, S_HORROR)) &&
                            Cast(c, e, S_HORROR, "psychic horror (healer, kill window)"))
                            return true;
                        if (!e->HasAuraType(SPELL_AURA_MOD_SILENCE) && Cast(c, e, S_SILENCE, "silence (healer, kill window)"))
                            return true;
                    }
        }
        // Psychic Horror the enemy healer in the kill window
        if (c.enemies.size() >= 2 && tgt && Hp(tgt) < 40.0f)
            for (Player* e : c.enemies)
                if (e != tgt && IsHealerP(e) && !InBreakableCc(e) && !Controlled(e) && BtPvp::DrAllows(e, Rank(c, S_HORROR)) &&
                    Cast(c, e, S_HORROR, "psychic horror (healer)"))
                    return true;
        // SF_MASSDISPEL: Divine Shield / Ice Block with time left on it
        if (ShadowFv(c, SF_MASSDISPEL) && !KickThreat(c, CastMsOf(c, P_MASSDISPEL) + 200))
            for (Player* e : c.enemies)
                for (uint32 imm : {uint32(A_DIVINE_SHIELD), uint32(A_ICE_BLOCK)})
                    if (Aura* a = e->GetAura(imm))
                        if (a->GetDuration() > 2500 && CastAt(c, e, P_MASSDISPEL, "mass dispel immunity"))
                        {
                            ShadowOf(c).baitMs = 0;
                            return true;
                        }
        // teammate CC off, enemy buffs off
        for (Player* a : c.allies)
            if (a != bot && DispelUseful(a, true) && Cast(c, a, P_DISPEL, "dispel teammate cc"))
                return true;
        if (!onMe && !guardPress && mana > 20.0f)
            for (Player* e : c.enemies)
                if (ShadowDispelOk(c, e) && Dist(bot, e) < 30.0f && Cast(c, e, P_DISPEL, "dispel enemy buff"))
                {
                    ShadowOf(c).offDispelMs = c.now;
                    return true;
                }
        if (mana < 50.0f && tgt && !InBreakableCc(tgt) && Cast(c, tgt, P_FIEND, "shadowfiend"))
            return true;
        // forms / buffs
        uint32 form = Rank(c, S_FORM);
        if (form && !bot->HasAura(form) && Cast(c, bot, S_FORM, "shadowform"))
            return true;
        uint32 ve = Rank(c, S_VE);
        if (ve && !bot->HasAura(ve) && !onMe && Cast(c, bot, S_VE, "vampiric embrace"))
            return true;
        if (Rank(c, P_INNERFIRE) && !bot->HasAura(Rank(c, P_INNERFIRE)) && !onMe && Cast(c, bot, P_INNERFIRE, "inner fire"))
            return true;
        // SF_STAND: hold the position and cast under the melee (the layer would kite with the instants only, or swing the
        // staff while we are rooted). The tick ends here, so the kite / dead-zone step of the layer does not run.
        if (ShadowFv(c, SF_STAND))
        {
            ShadowMem& m = ShadowOf(c);
            if (stand)
            {
                if (!m.standing)
                    Act(c, "stand and cast (no kite to win)");
                m.standing = true;
                if (MovingNow(bot) && c.s->moving)
                    StopMove(c);
                Unit* t = tgt;
                if (onMe && (!t || Dist(bot, t) > 34.0f || !Los(bot, t)))
                    t = onMe;
                if (t && !Casting(bot))
                {
                    g_shadowStand = true;
                    ShadowRotation(c, t, mana, false);
                    g_shadowStand = false;
                }
                return true;
            }
            m.standing = false;
        }
        return false;
    }

    bool ShadowRotation(Ctx& c, Unit* t, float mana, bool moving)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t) || TeamKeepClean(c, t))
            return false;
        // SF_NOWASTE: nothing into Cloak of Shadows / Anti-Magic Shell / Spell Reflection (other enemies still get SW:Pain)
        bool const noWaste = ShadowFv(c, SF_NOWASTE);
        bool const walled = noWaste && MageSpellWall(t);
        uint32 dp = Rank(c, S_DP), swp = Rank(c, P_SWP), vt = Rank(c, S_VT);
        if (!walled)
        {
            float th = Hp(t);
            if (th < 25.0f && Hp(bot) > 30.0f && Cast(c, t, S_SWD, "sw:death (execute)"))
                return true;
            if (dp && !t->HasAura(dp, bot->GetGUID()) && Cast(c, t, S_DP, "devouring plague"))
                return true;
            if (swp && !t->HasAura(swp, bot->GetGUID()) && Cast(c, t, P_SWP, "sw:pain"))
                return true;
            if (!moving)
            {
                if (ShadowBait(c))
                    return true;
                if (vt && !t->HasAura(vt, bot->GetGUID()) && ShadowCast(c, t, S_VT, "vampiric touch"))
                    return true;
                if (ShadowCast(c, t, P_MINDBLAST, "mind blast"))
                    return true;
                // shadow.spread bit 1 (guide: "apply Vampiric Touch to all enemies your allies are attacking"; bots put it
                // on 0.9 enemies per match): Vampiric Touch on the other enemy DPS while we are free to cast
                if ((uint32(Pm(c, PRM_SHADOW_SPREAD)) & 1u) && vt)
                    for (Player* e : c.enemies)
                        if (e != t && !IsHealerP(e) && !InBreakableCc(e) && !DamageImmune(e) && !(noWaste && MageSpellWall(e)) &&
                            !e->HasAura(vt, bot->GetGUID()) && Dist(bot, e) < 30.0f && Los(bot, e) &&
                            ShadowCast(c, e, S_VT, "vampiric touch (spread)"))
                            return true;
                // Mind Flay: its slow is the kite - a melee in it stays away while we channel
                if (ShadowCastOk(c, 1200) && !(!g_shadowStand && MageToRange(c, t, S_FLAY)) && Cast(c, t, S_FLAY, "mind flay"))
                    return true;
            }
        }
        // the other enemies get SW:Pain on the move
        // shadow.spread bit 2: the enemy healer is kept clean of this second SW:Pain (our warlock's Fear on it breaks on
        // DoT damage - warlock.r3 64 keeps its own DoTs off the healer for the same reason)
        bool const cleanHealer = (uint32(Pm(c, PRM_SHADOW_SPREAD)) & 2u) != 0;
        for (Player* e : c.enemies)
            if (e != t && swp && !TeamKeepClean(c, e) && !(cleanHealer && IsHealerP(e)) && !InBreakableCc(e) && !DamageImmune(e) && !(noWaste && MageSpellWall(e)) &&
                !e->HasAura(swp, bot->GetGUID()) && Dist(bot, e) < 30.0f && Los(bot, e) && Cast(c, e, P_SWP, "sw:pain (2nd)"))
                return true;
        if (walled)
            return false;
        if (moving && Hp(bot) > 50.0f && Cast(c, t, S_SWD, "sw:death (moving)"))
            return true;
        // standing under a melee with its kick ready: the instant goes out instead of nothing
        if (g_shadowStand && Hp(bot) > 50.0f && Cast(c, t, S_SWD, "sw:death (standing)"))
            return true;
        return false;
    }

    bool ShadowKick(Ctx& c, Player*, Player*, float) { return CasterKick(c, S_SILENCE, "silence (cast)"); }

    RangedSpec const SPEC_PRIEST_SHADOW = {&KIT_SHADOW, &ShadowRotation, nullptr, &ShadowMaintain, nullptr, &ShadowKick};
}  // namespace BrainImpl
