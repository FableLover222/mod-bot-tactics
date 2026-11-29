/*
 * mod-bot-tactics - PvP brain: mage = RANGED role + KIT_MAGE + these hooks. This file holds the mage layer shared by
 * the three trees (reflexes in Maintain: cast hold / fake cast, Ice Block, Cold Snap, Blink, Frost Nova, Deep Freeze,
 * water elemental Freeze, Polymorph, Evocation, Spellsteal, Mirror Image, Ice Barrier, armor) and the Frost rotation.
 * SpecMageFire.h / SpecMageArcane.h add their rotations on top.
 *
 * The ranged layer is the hunter model (kite and fire instants on the move, stand once the gap is open). A mage's
 * damage is cast-time, so the spec decides itself when a cast can finish: no ready interrupt in reach and no free
 * melee arriving before the cast ends (MageCastOk). A cast in flight holds the position while it still finishes
 * before the melee arrives, and is cancelled when an interrupt comes into reach - except a cast of the bait school
 * (the fake cast: Frost baits with Fireball, Fire / Arcane with Frostbolt; a kick then locks the school we do not need).
 */

namespace BrainImpl
{
    enum : uint32
    {
        M_FROSTBOLT = 116, M_ICELANCE = 30455, M_NOVA = 122, M_BLINK = 1953, M_POLY = 118, M_CS = 2139,
        M_ICEBLOCK = 45438, M_COLDSNAP = 11958, M_DEEPFREEZE = 44572, M_BARRIER = 11426, M_STEAL = 30449,
        M_MIRROR = 55342, M_EVOC = 12051, M_VEINS = 12472, M_ELEMENTAL = 31687, M_PET_FREEZE = 33395, M_CONE = 120,
        M_FIREBLAST = 2136, M_FIREBALL = 133, M_FFB = 44614, M_PYRO = 11366, M_LIVINGBOMB = 44457, M_DRAGONS = 31661,
        M_BLASTWAVE = 11113, M_COMBUST = 11129, M_SCORCH = 2948, M_ABLAST = 30451, M_AMISSILES = 5143,
        M_ABARRAGE = 44425, M_APOWER = 12042, M_POM = 12043, M_SLOW = 31589, M_MAGEARMOR = 6117,
        M_MOLTEN = 30482, M_ICEARMOR = 7302, M_FROSTARMOR = 168, M_REMOVECURSE = 475, M_FROSTWARD = 6143, M_FIREWARD = 543,
        M_CONJURE_GEM = 759,  // Conjure Mana Gem rank 1 (Agate); Rank() picks the known top rank (Mana Sapphire 42985)
        // auras
        MA_FOF = 44544, MA_FOF2 = 74396, MA_BRAINFREEZE = 57761, MA_HOTSTREAK = 48108, MA_BARRAGE = 44401,
        MA_HYPOTHERMIA = 41425, MA_AB_STACK = 36032, MA_WATER_ELEMENTAL = 510
    };

    Kit MakeMageKit()
    {
        Kit k;
        k.interrupt[0] = M_CS;
        k.ccHealer[0] = M_POLY;
        // burst (Icy Veins / Combustion / Arcane Power) goes out from MageReflexes, not the ranged layer: it is held
        // while an enemy that can steal / purge it is free (casters9: a pre-fight Icy Veins stolen by the old mage at 5 s)
        return k;
    }
    Kit const KIT_MAGE_FROST = MakeMageKit();

    // per-bot mage memory (the shared BotState stays untouched)
    struct MageMem
    {
        uint32 baitMs = 0;
        uint32 polyMs = 0;
        uint32 blinkMs = 0;
        uint32 freezeMs = 0;
        uint32 evocMs = 0;
        uint32 stealMs = 0;
        uint32 summonMs = 0;
        // mage.fable_variant MF_STEALTH: Arcane Explosion pulses of this stealth episode
        uint32 aeMs = 0;
        uint32 aeN = 0;
        uint32 stealthMs = 0;  // when this stealth episode began
        uint32 petMs = 0;  // MF_PET: last attack order to the elemental
        uint32 ibExitMs = 0;  // mage.iceblock_fix: when we left Ice Block (exit sequence window)
        uint32 rgateMs = 0;   // mage.kick_respect: since when the "snared under a melee" gate holds
        uint32 rbaitMs = 0;   // mage.kick_respect: start of the Fireball bait
        uint32 rokMs = 0;     // mage.kick_respect: last Frostbolt started un-kicked
    };
    std::mutex g_mageLock;
    std::unordered_map<uint64, MageMem> g_mage;

    // The cast u is still casting: a finished cast of a projectile spell (Frostbolt, Shadow Bolt ...) stays in the
    // generic slot as SPELL_STATE_DELAYED while it flies - that is not a cast to hold or cancel (cancelling it deletes
    // the bolt in the air), and the next cast may start (casters11: 850 ms idle after every Frostbolt, old AI 140 ms)
    Spell* CastingNow(Unit* u)
    {
        Spell* sp = u->GetCurrentSpell(CURRENT_GENERIC_SPELL);
        return sp && sp->getState() != SPELL_STATE_DELAYED ? sp : nullptr;
    }

    // Our Water Elemental (entry 510): a minion, not the Player::GetPet() pet - GetPet() is null for it, so the old check
    // re-summoned over a living one and burned Cold Snap at 10 s (casters18 mirror: 18 Waterbolts per duel vs 37)
    // perm (mage.fable_variant MF_PET): also the permanent elemental of Glyph of Eternal Water (entry 37994, a real pet
    // without Freeze). The PvE frost premade carries that glyph; the brain did not know the entry, cast Summon Water
    // Elemental over the living pet at the start of every fight and Cold Snap 10 s later to do it again.
    Creature* WaterElemental(Player* bot, bool perm = false)
    {
        if (Pet* p = bot->GetPet())
            if (p->IsAlive() && (p->GetEntry() == 510 || (perm && p->GetEntry() == 37994)))
                return p;
        for (Unit* u : bot->m_Controlled)
            if (u && u->IsAlive() && (u->GetEntry() == 510 || (perm && u->GetEntry() == 37994)) && u->ToCreature())
                return u->ToCreature();
        return nullptr;
    }

    // ------------------------------------------------------------------------------------------------
    // mage.fable_variant (bits; 0 = the rules before). Night round 2026-11-18, E:\WoW\build\fable_ranged_rogue.md:
    //   MF_PET     Water Elemental: the glyphed permanent one counts as ours; it is sent at the damage target every
    //              tick (a guardian only follows its own aggro); Freeze is used on the damage target at range (8 s of
    //              shatter casts), not only as a peel after Frost Nova; the summon also goes out under a melee.
    //   MF_BLOCK   Ice Block in time: below 30% when attacked (was 22%), below 40% with a free melee on us and Frost
    //              Nova and Blink both down; left once Frost Nova is ready again instead of sitting it out.
    //   MF_IMMUNE  nothing targeted into Cloak of Shadows / Anti-Magic Shell (the casts were resisted), no Frost Nova /
    //              Deep Freeze into them; one Ice Lance takes a Spell Reflection off.
    //   MF_STEALTH the enemy is in stealth (duel start, Vanish): Ice Barrier up, Frost Nova at once when it vanished
    //              next to us, then Arcane Explosion pulses while it can be within 10 yd (AoE breaks stealth).
    // ------------------------------------------------------------------------------------------------
    //   MF_WINDOW  our own control is a cast window: a stunned target next to us (Deep Freeze) gets Frostbolts at once
    //              instead of a walk "out of the dead zone" (RoleRanged.h); snared next to a melee we rooted, Blink out of
    //              its reach instead of crawling.
    //   MF_CAST    Frostbolts instead of a kite that only has Ice Lance (vs Ret: 71 kite moves, 1.75 Frostbolts, 7 wand
    //              shots per duel - out of mana). A cast with <= 1.2 s left is not dropped because "the melee arrives"
    //              (only a ready kick cancels it); and with a free melee on us that we cannot leave - it has Hand of
    //              Freedom, we are snared, or Frost Nova and Blink are both down - and no kick ready in its reach, the mage
    //              stands and casts (Ice Barrier takes the pushback).
    enum : uint32 { MF_PET = 1, MF_BLOCK = 2, MF_IMMUNE = 4, MF_STEALTH = 8, MF_WINDOW = 16, MF_CAST = 32, MF_CAST2 = 64, MF_OPEN = 128,
                    M_AEXPLOSION = 1449 };
    inline bool MageFvRaw(Ctx& c, uint32 bit)
    {
        return c.bot->getClass() == CLASS_MAGE && (uint32(Pm(c, PRM_MAGE_FABLE_VARIANT)) & bit) != 0;
    }

    // The whole variant is off against a Feral druid (a druid that fights in melee). Measured on the same bench and lanes,
    // Frost mage wins: baseline 32/64; bits 1-16 16/32; with MF_CAST 32/96, and 6-7 of 16 in seat A with every build that
    // had any of the bits (baseline 9 and 11). No bit helped there, so the rules before stay.
    bool MageDruidMelee(Ctx& c)
    {
        for (Player* e : c.enemies)
            if (e->getClass() == CLASS_DRUID && IsMeleeP(e))
                return true;
        return false;
    }

    inline bool MageFv(Ctx& c, uint32 bit) { return MageFvRaw(c, bit) && !MageDruidMelee(c); }

    // MF_IMMUNE: a targeted spell does not land on u now (Cloak of Shadows, Anti-Magic Shell) or comes back (Spell
    // Reflection)
    inline bool MageSpellWall(Unit* u) { return u->HasAura(31224) || u->HasAura(48707) || u->HasAura(23920); }

    MageMem& MageOf(Ctx& c)
    {
        std::lock_guard<std::mutex> lock(g_mageLock);
        return g_mage[c.bot->GetGUID().GetRawValue()];
    }

    uint32 CastMsOf(Ctx& c, uint32 first)
    {
        uint32 id = Rank(c, first);
        if (!id)
            return 0;
        SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
        if (!si)
            return 0;
        if (si->IsChanneled())
            return uint32(std::max<int32>(0, si->GetDuration()));
        return si->CalcCastTime(c.bot);
    }

    bool InstantNow(Ctx& c, uint32 first)
    {
        uint32 id = Rank(c, first);
        SpellInfo const* si = id ? sSpellMgr->GetSpellInfo(id) : nullptr;
        return si && !si->IsChanneled() && si->CalcCastTime(c.bot) <= 0;
    }

    // remaining ms of the longest root on u
    int32 RootLeft(Unit* u)
    {
        int32 best = 0;
        for (auto const& kv : u->GetAppliedAuras())
        {
            if (kv.second->IsPositive())
                continue;
            Aura const* a = kv.second->GetBase();
            if (a->GetSpellInfo()->HasAura(SPELL_AURA_MOD_ROOT))
                best = std::max(best, a->GetDuration());
        }
        return best;
    }

    // Seconds until the first enemy melee can hit us (control left + run time; a ready gap closer in its range = now).
    float MeleeEta(Ctx& c)
    {
        Player* bot = c.bot;
        float best = 99.0f;
        for (Player* e : c.enemies)
        {
            if (!IsMeleeP(e) || InBreakableCc(e))
                continue;
            // core.cast_victim (owner 2026-11-27, SPRIEST_R2 round 6 generalised): only a melee that is on us (victim /
            // target) holds or cancels our casts - a melee busy with a teammate did too, so casters in 3v3 cast
            // instants only (Shadow priest: 0.9 Mind Flay per minute, almost no Vampiric Touch / Mind Blast)
            if (Pm(c, PRM_CORE_CAST_VICTIM) > 0.5f && e->GetVictim() != bot && e->GetTarget() != bot->GetGUID())
                continue;
            float hold = float(std::max(HardCcLeft(e), Rooted(e) ? RootLeft(e) : 0)) / 1000.0f;
            float d = std::max(0.0f, Dist(bot, e) - 5.0f);
            float sp = std::max(1.0f, 7.0f * e->GetSpeedRate(MOVE_RUN));
            float t = hold + d / sp;
            if (!Rooted(e) && hold <= 0.0f)
                for (GapCloserInfo const& g : ENEMY_GAPCLOSERS)
                {
                    float de = Dist(e, bot);
                    if (e->getClass() == g.cls && de >= g.minR && de <= g.maxR && e->HasSpell(g.spell) &&
                        e->GetSpellCooldownDelay(g.spell) == 0)
                        t = std::min(t, 0.4f);
                }
            best = std::min(best, t);
        }
        return best;
    }

    // a cast of castMs can finish: no interrupt reaches us in time, no melee arrives before it ends (rooted ourselves:
    // we cannot run anyway)
    // An interrupt we can play around: a kicker in melee reach (or about to be). A ranged interrupt (Counterspell,
    // Silencing Shot, Spell Lock from 30 yd) cannot be dodged by holding the cast - holding only costs the damage
    // (v2 vs MM hunter: 70 Frostbolts in 32 duels, 2-30; the old AI casts through and went 6-26).
    // a mana user below 8% cannot pay its Counterspell / Silence / Wind Shear (casters20 mirror timeout: we baited an
    // old mage at 0% mana with 10 Fireballs while it sat at 23%)
    bool KickAffordable(Player* e)
    {
        return e->getPowerType() != POWER_MANA || !e->GetMaxPower(POWER_MANA) ||
               100.0f * e->GetPower(POWER_MANA) / e->GetMaxPower(POWER_MANA) >= 8.0f;
    }

    Player* KickThreat(Ctx& c, uint32 castMs)
    {
        Player* thr = InterruptThreat(c, castMs);
        thr = thr && Dist(c.bot, thr) <= 10.0f && KickAffordable(thr) ? thr : nullptr;
        return MgThreat(c, thr, castMs, false);  // mg.mode bit 2 (MindGames.h): a ready kick rolls real / fake / hold
    }

    // set by a caster that stands and casts under a melee on purpose (warlock AF_TURRET): only a ready kick stops a cast
    thread_local bool g_castUnderMelee = false;

    // mage.kick_respect (Frost R3): snared under a melee we cannot leave, its Kick ready. Fear of the Kick shut every
    // cast (0 Frostbolts in 9 duels vs a rogue that never kicked). Now: a Fireball bait (a Fire lock costs only Fire
    // Blast), un-kicked -> Frostbolts for the next 8 s; kicked -> its cooldown clears the threat (InterruptThreat).
    bool KickRespectOn(Ctx& c)
    {
        return c.bot->getClass() == CLASS_MAGE && Pm(c, PRM_MAGE_KICK_RESPECT) > 0.5f && !MageDruidMelee(c);
    }

    bool KickRespectGate(Ctx& c)
    {
        Player* bot = c.bot;
        MageMem& m = MageOf(c);
        bool ok = false;
        if (KickRespectOn(c) && Hp(bot) >= 30.0f)
        {
            Player* on = MeleeOn(c, bot, 8.0f);
            if (on && !Rooted(on) && !PhysImmune(on) && !on->HasAura(A_BLADESTORM) &&
                (on->HasAura(A_HOF) || Slowed(bot) || (OnCd(bot, Rank(c, M_NOVA)) && OnCd(bot, Rank(c, M_BLINK)))))
                ok = true;
        }
        if (!ok)
            m.rgateMs = 0;
        else if (!m.rgateMs)
            m.rgateMs = c.now | 1;
        return ok;
    }

    // the bait went through (or a Frostbolt started since) and no kick came: Frostbolts are free for a while
    bool KickRespectFree(Ctx& c)
    {
        MageMem& m = MageOf(c);
        uint32 fbCast = CastMsOf(c, M_FIREBALL);
        if (m.rbaitMs && c.now - m.rbaitMs >= fbCast + 150 && c.now - m.rbaitMs < 9000)
            return true;
        return m.rokMs && c.now - m.rokMs < 8000;
    }

    bool KickRespectAllows(Ctx& c) { return KickRespectOn(c) && KickRespectGate(c) && KickRespectFree(c); }

    bool MageCastOk(Ctx& c, uint32 castMs)
    {
        if (g_castUnderMelee)
            return !KickThreat(c, castMs + 200);
        if (KickThreat(c, castMs + 200) && !KickRespectAllows(c))
            return false;
        return Rooted(c.bot) || MeleeEta(c) > float(castMs) / 1000.0f + 0.3f;
    }

    // A cast in flight: 1 = keep it going (lands before the melee / no interrupt reaches us), 0 = go on with the tick
    // (it was cancelled, or the layer may move and cancel it). A cast of baitSchool (fake cast) is never cancelled.
    // Shared by the caster specs (Shadow, Elemental, Balance).
    int CasterInFlight(Ctx& c, uint32 baitSchool)
    {
        Player* bot = c.bot;
        if (Spell* cs = CastingNow(bot))
        {
            int32 left = cs->GetCastTimeRemaining();
            bool bait = baitSchool && cs->GetSpellInfo()->GetSchoolMask() == baitSchool;
            if (!bait && left > 200 && KickThreat(c, uint32(left)))
            {
                bot->InterruptSpell(CURRENT_GENERIC_SPELL);
                Act(c, "cancel cast (interrupt threat)");
                return 0;
            }
            if (Rooted(bot) || BtPvp::IsCcSpell(cs->GetSpellInfo()) || MeleeEta(c) > float(left) / 1000.0f)
                return 1;
            // the melee arrives first: drop it now so the peels / the kite can go out this tick
            bot->InterruptSpell(CURRENT_GENERIC_SPELL);
            Act(c, "cancel cast (melee arrives)");
            return 0;
        }
        if (bot->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
        {
            if (InterruptThreat(c, 600) || (MeleeEta(c) < 0.5f && !Rooted(bot)))
            {
                bot->InterruptSpell(CURRENT_CHANNELED_SPELL);
                Act(c, "cancel channel (threat)");
                return 0;
            }
            return 1;
        }
        return 0;
    }

    // MF_CAST: stand and cast under the melee on us (see the enum)
    bool MageTurret(Ctx& c)
    {
        if (!MageFv(c, MF_CAST) && !KickRespectOn(c))
            return false;
        Player* bot = c.bot;
        Player* on = MeleeOn(c, bot, 8.0f);
        if (!on || Rooted(on) || Hp(bot) < 30.0f || PhysImmune(on))
            return false;
        if (KickThreat(c, CastMsOf(c, M_FROSTBOLT) + 200) && !(KickRespectOn(c) && KickRespectGate(c)))
            return false;
        // (64 MF_CAST2: also a free melee that is simply not slower than us - Pursuit of Justice, a cleansed snare)
        if (MageFv(c, MF_CAST2) && !Slowed(on) && on->GetSpeedRate(MOVE_RUN) >= bot->GetSpeedRate(MOVE_RUN) - 0.01f &&
            OnCd(bot, Rank(c, M_NOVA)))
            return true;
        return on->HasAura(A_HOF) || Slowed(bot) || (OnCd(bot, Rank(c, M_NOVA)) && OnCd(bot, Rank(c, M_BLINK)));
    }

    bool MageFrozen(Ctx& c, Unit* t)
    {
        return t->HasAuraState(AURA_STATE_FROZEN) || c.bot->HasAura(MA_FOF) || c.bot->HasAura(MA_FOF2);
    }

    // the target is really frozen (not only Fingers of Frost)
    bool TargetFrozen(Unit* t) { return t->HasAuraState(AURA_STATE_FROZEN); }

    // Range keeper for cast-time spells: the ranged layer walks in only beyond 33 yd, mage spells reach 30 (35 with
    // Arctic Reach / Flame Throwing). Returns true when it moved.
    bool MageToRange(Ctx& c, Unit* t, uint32 first)
    {
        uint32 id = Rank(c, first);
        SpellInfo const* si = id ? sSpellMgr->GetSpellInfo(id) : nullptr;
        if (!si)
            return false;
        float maxR = si->GetMaxRange(false, c.bot);
        if (Dist(c.bot, t) > maxR - 1.0f || !Los(c.bot, t))
        {
            MoveTo(c, t->GetPositionX(), t->GetPositionY(), t->GetPositionZ(), "to spell range");
            return true;
        }
        return false;
    }

    // Blink away from `from` (it goes forward: we turn our back to it). Duel area: the facing whose landing stays inside.
    bool MageBlinkAway(Ctx& c, Unit* from, char const* why)
    {
        Player* bot = c.bot;
        uint32 id = Rank(c, M_BLINK);
        if (!id || !Ready(c, id))
            return false;
        float f = 0.0f;
        if (from)
        {
            if (!LeapFacing(c, from, f))
                return false;
            f = Position::NormalizeOrientation(f + float(M_PI));
        }
        else
            f = bot->GetOrientation();
        if (MovingNow(bot))
            StopMove(c);
        bot->SetOrientation(f);
        bot->SetFacingTo(f);
        if (Cast(c, bot, M_BLINK, why, true))
        {
            MageOf(c).blinkMs = c.now;
            c.s->kiteUntil = c.now + 1500;
            return true;
        }
        return false;
    }

    // enemies (not controlled) hitting / casting at u
    int AttackersOf(Ctx& c, Unit* u)
    {
        int n = 0;
        for (Player* e : c.enemies)
            if (!Controlled(e) && (e->GetVictim() == u || (e->GetTarget() == u->GetGUID() && !IsMeleeP(e))))
                ++n;
        return n;
    }

    // Hook for a hard-controlled caster (called from BrainImpl::Hook's Controlled branch, before BreakCc): a mage
    // stunned with an enemy on it Blinks out (Blink is usable while stunned and removes the stun). true = acted.
    bool CasterWhileControlled(Ctx& c)
    {
        Player* bot = c.bot;
        if (bot->getClass() != CLASS_MAGE || !bot->HasAuraType(SPELL_AURA_MOD_STUN) || bot->HasAura(M_ICEBLOCK))
            return false;
        if (HardCcLeft(bot) < 1500 || c.now - MageOf(c).blinkMs < 1000)
            return false;
        Player* threat = MeleeOn(c, bot, 8.0f);
        if (!threat && AttackersOf(c, bot) == 0)
            return false;
        return MageBlinkAway(c, threat, "blink (out of stun)");
    }

    // a ward (Frost / Fire Ward, any rank) of the given rank-1 id up on u
    // (explicit rank lists: the ward ranks are not chained in spell_ranks here - GetFirstSpellInChain(43010) is 43010, so the
    // chain check never saw a max-rank Fire Ward and a reflected Flame Shock killed our Ele at 1 HP: casters26 draw)
    bool HasWard(Unit* u, uint32 first)
    {
        static uint32 const FIRE[] = {543, 8457, 8458, 10223, 10225, 27128, 43010};
        static uint32 const FROST[] = {6143, 8461, 8462, 10177, 28609, 32796, 43012};
        for (auto const& kv : u->GetAppliedAuras())
        {
            if (!kv.second->IsPositive())
                continue;
            if (sSpellMgr->GetFirstSpellInChain(kv.first) == first)
                return true;
            if (first == 543)
                for (uint32 id : FIRE)
                    if (kv.first == id)
                        return true;
            if (first == 6143)
                for (uint32 id : FROST)
                    if (kv.first == id)
                        return true;
        }
        return false;
    }

    bool MageArmorUp(Player* bot)
    {
        for (uint32 a : {M_MAGEARMOR, M_MOLTEN, M_ICEARMOR, M_FROSTARMOR})
        {
            uint32 last = sSpellMgr->GetLastSpellInChain(a);
            for (uint32 id = last ? last : a, guard = 0; id && guard < 12; ++guard)
            {
                if (bot->HasAura(id))
                    return true;
                uint32 prev = sSpellMgr->GetPrevSpellInChain(id);
                if (!prev || prev == id)
                    break;
                id = prev;
            }
        }
        return false;
    }

    // Spellsteal: the buffs worth a GCD and the mana (freedom / protection / burst / healing / mana)
    // Spellsteal / Purge / Devour Magic take a random stealable buff: worth it only when the valuable ones are at least
    // half of the target's stealable buffs (v6: 5 steals per mirror duel, each took Arcane Intellect / armor / ward
    // while Icy Veins stayed up)
    bool StealWorth(Unit* e, bool lean = false, bool must = false)
    {
        int worth = 0, all = 0;
        // team.dispel_must: these are worth the GCD whatever else is on the target
        // (the dispel picks at random among the magic buffs: worth it when 2 picks take one of them at least 1 time in 4)
        if (must)
        {
            uint32 mt = 0, mm = 0;
            for (auto const& kv : e->GetAppliedAuras())
            {
                if (!kv.second->IsPositive() || kv.second->GetBase()->IsPassive())
                    continue;
                SpellInfo const* si = kv.second->GetBase()->GetSpellInfo();
                if (si->Dispel != DISPEL_MAGIC || (si->AttributesEx4 & SPELL_ATTR4_CANNOT_BE_STOLEN))
                    continue;
                ++mt;
                int32 const d = kv.second->GetBase()->GetDuration();
                if (d >= 0 && d < 1500)
                    continue;
                switch (sSpellMgr->GetFirstSpellInChain(si->Id))
                {
                    case 33206: case 1022: case 31884: case 2825: case 32182: case 10060: case 1044: case 29166: case 6940:
                        ++mm;
                        break;
                    case 17:
                        if (e->GetHealthPct() < 70.0f)
                            ++mm;
                        break;
                    default:
                        break;
                }
            }
            if (mm && (mt <= 2 || 1.0f - float((mt - mm) * (mt - mm - 1)) / float(mt * (mt - 1)) >= 0.25f))
                return true;
        }
        for (auto const& kv : e->GetAppliedAuras())
        {
            if (!kv.second->IsPositive())
                continue;
            SpellInfo const* si = kv.second->GetBase()->GetSpellInfo();
            if (si->Dispel != DISPEL_MAGIC || (si->AttributesEx4 & SPELL_ATTR4_CANNOT_BE_STOLEN))
                continue;
            ++all;
            if (kv.second->GetBase()->GetDuration() < 3000 && kv.second->GetBase()->GetDuration() >= 0)
                continue;
            uint32 f = sSpellMgr->GetFirstSpellInChain(si->Id);
            if (lean && (f == 974 || f == 53601 || f == 16188 || f == 17116))
                continue;  // team.dispel_lean: one charge / cheap recast, not worth the GCD
            if (lean && (f == 2825 || f == 32182))
            {
                ++worth;  // team.dispel_lean: Bloodlust / Heroism
                continue;
            }
            switch (f)
            {
                case 1044:   // Hand of Freedom
                case 1022:   // Hand of Protection
                case 6940:   // Hand of Sacrifice
                case 53601:  // Sacred Shield
                case 54428:  // Divine Plea
                case 31884:  // Avenging Wrath
                case 29166:  // Innervate
                case 10060:  // Power Infusion
                case 12472:  // Icy Veins
                case 12042:  // Arcane Power
                case 974:    // Earth Shield
                case 16188:  // Nature's Swiftness (shaman)
                case 17116:  // Nature's Swiftness (druid)
                    ++worth;
                    break;
                // absorbs only in the kill window (casters13p mirror timeouts: the old mage sat at 19% for 70 s
                // behind Ice Barrier / Mana Shield / Frost Ward recasts, our Frostbolts did 0 damage)
                case 11426:  // Ice Barrier
                case 1463:   // Mana Shield
                case 17:     // Power Word: Shield
                case 6143:   // Frost Ward
                case 543:    // Fire Ward
                    if (e->GetHealthPct() < 40.0f)
                        ++worth;
                    break;
                default:
                    break;
            }
        }
        return worth > 0 && worth * 2 >= all;
    }

    // An enemy that would take a burst buff off us (Spellsteal / Purge / Dispel Magic) is free and has mana for it
    bool BuffStealerUp(Ctx& c)
    {
        for (Player* e : c.enemies)
        {
            if (Controlled(e) || Dist(c.bot, e) > 36.0f || ManaPct(e) < 15.0f)
                continue;
            if ((e->getClass() == CLASS_MAGE && e->HasSpell(M_STEAL)) ||
                (e->getClass() == CLASS_SHAMAN && (e->HasSpell(370) || e->HasSpell(8012))) ||
                (e->getClass() == CLASS_PRIEST && (e->HasSpell(527) || e->HasSpell(988))))
                return true;
        }
        return false;
    }

    // Interrupt reflex of the caster specs on top of the layer's (which takes only healer casts, CC and long casts): any
    // heal (a Shadow priest's Flash Heal), and in a duel any cast of a caster (a lockout of its school stops its damage).
    // casters9: Frost vs Shadow priest landed 14 Counterspells in 16 duels (11-5); the old Frost 28 (16-0).
    bool CasterKick(Ctx& c, uint32 spell, char const* what)
    {
        uint32 id = Rank(c, spell);
        if (!id || !Ready(c, id))
            return false;
        // never cut our own Evocation with a kick (owner 3v3 2026-11-25 16:27: Evocation at 1% mana cancelled 0.3 s in by
        // our own Counterspell on a heal; the mage stayed at 1-4% mana until it died)
        if (Spell* ch = c.bot->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
            if (sSpellMgr->GetFirstSpellInChain(ch->GetSpellInfo()->Id) == M_EVOC)
                return false;
        bool duel = c.enemies.size() == 1;
        for (Player* e : c.enemies)
        {
            Spell* sp = e->GetCurrentSpell(CURRENT_GENERIC_SPELL);
            if (!sp)
                sp = e->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
            if (!sp || InBreakableCc(e))
                continue;
            SpellInfo const* esi = sp->GetSpellInfo();
            bool channel = esi->IsChanneled();
            if (!channel && (sp->GetCastTime() < 1000 || sp->GetCastTimeRemaining() < 250))
                continue;
            bool heal = esi->IsPositive();
            // (a hunter only for Counterspell: it locks Aimed / Steady Shot for 8 s - the old Frost mage Counterspelled the MM
            // hunter 1.7x per duel; a 45 s Silence is not worth a Steady Shot)
            if (!heal && !(duel && !IsMeleeP(e) && (e->getClass() != CLASS_HUNTER || spell == M_CS)))
                continue;
            // our own cast in progress: the kick cancels it. Let ours land first when it ends before theirs; cancel it
            // only for a heal or a CC (casters22 Ele vs Shadow priest: 55 own Lightning Bolts cut by our Wind Shear)
            if (Spell* own = CastingNow(c.bot))
            {
                int32 ownLeft = own->GetCastTimeRemaining();
                int32 theirLeft = channel ? 100000 : sp->GetCastTimeRemaining();
                if (ownLeft + 150 < theirLeft)
                    continue;
                if (!heal && !BtPvp::IsCcSpell(esi))
                    continue;
            }
            if (!MgKickGate(c, e, sp))  // mg.mode bit 4 (MindGames.h): early / late / save / skip
                continue;
            if (Cast(c, e, spell, what, true))
                return true;
        }
        return false;
    }

    bool MageKick(Ctx& c, Player*, Player*, float) { return CasterKick(c, M_CS, "counterspell (cast)"); }

    // Flavor of the mage reflexes per tree
    // Frost R2 (E:/WoW/build/FABLE_MAGE_R2.md). 2v2 Frost mage + Disc vs Arms + Disc, 128 matches: the enemy priest
    // dispels our roots off its warrior 10.6 times per match, the mage Polymorphs 0.06 times and Deep Freezes the healer
    // 0.07 times - the healer is never controlled, so no root holds and no Frostbolt gets cast (1.1 per match).
    // mage.team_cc: bit 1 = Polymorph the free enemy healer whenever the cast is safe (before: only while the kill target
    // was below 50%), bit 2 = the elemental's Freeze and our Deep Freeze go to the enemy healer (5 s without dispels and
    // heals), and Deep Freeze is kept for it.
    // The free enemy healer of a team fight that is not our damage target, or nullptr
    Player* MageCcHealer(Ctx& c, Unit* tgt)
    {
        if (c.enemies.size() < 2)
            return nullptr;
        for (Player* e : c.enemies)
            if (IsHealerP(e) && e != tgt && e->IsAlive() && !Controlled(e) && !InBreakableCc(e) && !DamageImmune(e) &&
                !MageSpellWall(e))
                return e;
        return nullptr;
    }

    // ------------------------------------------------------------------------------------------------
    // mage.vs_healer (HEALER_SURVIVAL_R1.md). Owner 3v3 parena_20261126_013336 (rogue + Disc + Frost vs Arms + UH + HPal):
    // from 69 s our Frost mage (Blue) was alone with the Holy paladin for 174 s and never killed it. The paladin stood
    // 3.5 yd from the mage on average: 4 Hammer of Justice, 8 Judgement of Wisdom (mana back on its hits), 3 Divine
    // Plea; its mana went 61% -> 84%, ours 70% -> 11% before the one Evocation. The mage cast 0 Polymorph (the duel rule
    // "never against a healer"), stole only while above 50% mana (1 steal after 128 s), and its one Deep Freeze at 64%
    // was trinketed at once. Retail 3.3.5: sheep -> Evocation / drink, keep out of HoJ range (10 yd), steal Divine Plea
    // (wowhead.com/wotlk/spell=54428: 25% mana over 15 s) and Sacred Shield, burst into the trinket-less healer.
    enum : uint32
    {
        MVH_RANGE = 1,   // step out of its 10 yd while it is slowed / rooted
        MVH_EVO = 2,     // Polymorph it, then Evocation, below mage.vsh_mana
        MVH_DFHOLD = 4,  // Deep Freeze only below mage.vsh_df_hp or with its trinket down
        MVH_STEAL = 8,   // Spellsteal its Divine Plea / Sacred Shield / Hands at any mana
    };

    // the last enemy is a healer (arena endgame or a duel), or nullptr
    Player* MageLoneHealer(Ctx& c, uint32 bit)
    {
        if (!(uint32(Pm(c, PRM_MAGE_VS_HEALER)) & bit) || c.enemies.size() != 1)
            return nullptr;
        Player* e = c.enemies[0];
        return (e && e->IsAlive() && IsHealerP(e)) ? e : nullptr;
    }

    // MVH_STEAL: a buff of the healer worth a Spellsteal (20% of base mana, about 4% of our bar) at any mana: its mana /
    // throughput buffs always; Sacred Shield and the Hands only in a kill window (bench hs1, 1v1 arena: stealing every
    // Sacred Shield / Hand of Freedom at a 2.5 s gap made 19-29 steals per match, 100 -> 61% mana in 25 s)
    bool MageHealerStealWorth(Unit* e, bool killWin)
    {
        for (auto const& kv : e->GetAppliedAuras())
        {
            if (!kv.second->IsPositive())
                continue;
            SpellInfo const* si = kv.second->GetBase()->GetSpellInfo();
            if (si->Dispel != DISPEL_MAGIC || (si->AttributesEx4 & SPELL_ATTR4_CANNOT_BE_STOLEN))
                continue;
            if (kv.second->GetBase()->GetDuration() < 3000 && kv.second->GetBase()->GetDuration() >= 0)
                continue;
            switch (sSpellMgr->GetFirstSpellInChain(si->Id))
            {
                case 54428:  // Divine Plea
                case 29166:  // Innervate
                case 10060:  // Power Infusion
                case 31842:  // Divine Illumination
                case 16188:  // Nature's Swiftness (shaman)
                case 17116:  // Nature's Swiftness (druid)
                    return true;
                case 53601:  // Sacred Shield
                case 1044:   // Hand of Freedom
                case 1022:   // Hand of Protection
                case 974:    // Earth Shield
                    if (killWin)
                        return true;
                    break;
                default:
                    break;
            }
        }
        return false;
    }

    struct MageFlavor
    {
        uint32 mainSchool;   // the school we deal damage with (a kick there costs us)
        uint32 baitSpell;    // cast of another school, started as the fake cast
        uint32 armorMelee;   // armor vs a team with melee
        uint32 armorCaster;  // armor otherwise
    };

    // mage.iceblock_fix (Frost R3): Ice Block is a stun aura, so the brain's Controlled branch returned before the
    // leave-early rules ran (7 of 7 blocks lasted 10 s). Called from that branch: the same rules, then the exit
    // sequence (MageIceExit) takes over on the next tick. true = the block was cancelled this tick.
    bool MageIceBlockControlled(Ctx& c)
    {
        Player* bot = c.bot;
        if (bot->getClass() != CLASS_MAGE || (uint32(Pm(c, PRM_MAGE_ICEBLOCK_FIX)) & 1u) == 0 || !bot->HasAura(M_ICEBLOCK))
            return false;
        Aura* ib = bot->GetAura(M_ICEBLOCK);
        if (!ib)
            return false;
        int32 const left = ib->GetDuration();
        int32 const elapsed = ib->GetMaxDuration() - left;
        int attackers = AttackersOf(c, bot);
        Player* closeBy = MeleeOn(c, bot, 10.0f);
        uint32 const ibMax = uint32(Pm(c, PRM_MAGE_IB_STEALTH_MS));
        Unit* duelOpp = bot->duel ? bot->duel->Opponent : nullptr;
        char const* why = nullptr;
        if (ibMax && duelOpp && (duelOpp->getClass() == CLASS_ROGUE || duelOpp->getClass() == CLASS_DRUID) && elapsed >= int32(ibMax))
            why = "cancel ice block (duel vs stealth class)";
        else if (elapsed >= 2000 && !closeBy && attackers == 0)
            why = "cancel ice block (safe)";
        else if (elapsed >= 3000 && closeBy && MageFv(c, MF_BLOCK) && Rank(c, M_NOVA) && !OnCd(bot, Rank(c, M_NOVA)) &&
                 !closeBy->HasAura(A_HOF) && !closeBy->HasAura(A_BLADESTORM) && !MageSpellWall(closeBy) &&
                 BtPvp::DrAllows(closeBy, Rank(c, M_NOVA)))
            why = "cancel ice block (nova ready)";
        if (!why)
            return false;
        bot->RemoveAura(M_ICEBLOCK);
        MageOf(c).ibExitMs = c.now | 1;
        MageOf(c).aeN = 0;
        Act(c, why);
        return true;
    }

    // mage.iceblock_fix bit 2: the four seconds after Ice Block ended. Ice Barrier at once; Cold Snap when Barrier is
    // still on cooldown (it resets Barrier and the next Ice Block); Arcane Explosion pulses when a stealthed enemy can be
    // next to us. Frost Nova is not spent here: it waits for the re-opener (the Nova rule fires on a visible melee).
    bool MageIceExit(Ctx& c, bool attacked)
    {
        Player* bot = c.bot;
        MageMem& m = MageOf(c);
        if ((uint32(Pm(c, PRM_MAGE_ICEBLOCK_FIX)) & 2u) == 0 || !m.ibExitMs)
            return false;
        if (c.now - m.ibExitMs > 4000 || bot->HasAura(M_ICEBLOCK))
        {
            if (!bot->HasAura(M_ICEBLOCK))
                m.ibExitMs = 0;
            return false;
        }
        if (Casting(bot))
            return false;
        uint32 const barrier = Rank(c, M_BARRIER);
        if (barrier && !bot->HasAura(barrier) && Cast(c, bot, M_BARRIER, "ice barrier (after ice block)"))
            return true;
        if (barrier && !bot->HasAura(barrier) && OnCd(bot, barrier) && Rank(c, M_COLDSNAP) && Ready(c, Rank(c, M_COLDSNAP)) &&
            Cast(c, bot, M_COLDSNAP, "cold snap (after ice block exit)"))
            return true;
        bool reach = false;
        for (Ctx::Ghost const& g : c.hidden)
            if (g.p && g.p->IsAlive() && g.p->HasStealthAura() && g.age < 8000 &&
                bot->GetDistance(g.x, g.y, g.z) <= 10.0f + 9.0f * float(g.age) / 1000.0f)
                reach = true;
        if (!reach && bot->duel && bot->duel->Opponent && bot->duel->Opponent->IsAlive() && bot->duel->Opponent->HasStealthAura())
            reach = true;
        if (reach && !attacked && m.aeN < 5 && ManaPct(bot) > 30.0f && c.now - m.aeMs > 1400 &&
            Cast(c, bot, M_AEXPLOSION, "arcane explosion (after ice block)"))
        {
            m.aeMs = c.now;
            ++m.aeN;
            return true;
        }
        return false;
    }

    // ------------------------------------------------------------------------------------------------
    // mage.peel (MAGE_PEEL_R1.md, owner 3v3 replays 2026-11-25): a DK / Feral trained our Disc and the Frost mage cast
    // 0 Deep Freezes and no Frost Nova on it; the Polymorph peel is (rightly) blocked by DoTs; the elemental's Freeze
    // went only to a melee next to the mage. This peel uses only CC that damage does not end at once:
    //   bit 1  Water Elemental Freeze (33395: 30 yd, ground target, roots up to 8 s) on the melee, then Deep Freeze
    //          (44572: 5 s stun, frozen targets only - Fingers of Frost counts, 30 s cooldown);
    //   bit 2  our healer below mage.peel_nova_hp and the melee within mage.peel_walk_yd of Frost Nova reach
    //          (122 / 42917: 10 yd around the caster, roots up to 8 s): walk in and Nova;
    //   bit 4  no root possible (cooldowns, DR, Hand of Freedom): Cone of Cold (120 / 42931: 10 yd cone, 50% slow 8 s)
    //          or Frostbolt (116 / 42842: 30 yd, 40% slow 9 s) on it.
    // Sources: wowhead.com/wotlk/spell=33395, 44572, 44544, 42917, 42931, 42842; warcraft.wiki.gg "Diminishing
    // returns" (WotLK: 100 / 50 / 25 % then immune, reset after 15 s). DR groups as AC implements them
    // (SpellMgr::GetDiminishingReturnsGroupForSpell): Frost Nova and Freeze share "controlled root" (SpellIconID 193),
    // Deep Freeze is "controlled stun" - checked with BtPvp::DrAllows (full or half duration only) and again in Cast().
    // true = acted this tick.
    bool MagePeel(Ctx& c, Player* onMe)
    {
        Player* bot = c.bot;
        uint32 const bits = uint32(Pm(c, PRM_MAGE_PEEL));
        if (!(bits & 7u) || c.enemies.size() < 2)
            return false;
        // the pressed teammate and the melee on it: our healer first, then the lowest teammate
        Player* vic = nullptr;
        Player* mel = nullptr;
        float vicScore = 0.0f;
        for (Player* a : c.allies)
        {
            if (a == bot || !a->IsAlive() || DamageImmune(a))
                continue;
            bool const isHealer = a == c.healer;
            float const line = isHealer ? Pm(c, PRM_MAGE_PEEL_HEAL_HP) : Pm(c, PRM_MAGE_PEEL_HP);
            if (Hp(a) >= line)
                continue;
            Player* best = nullptr;
            for (Player* e : c.enemies)
            {
                if (!IsMeleeP(e) || Controlled(e) || InBreakableCc(e) || DamageImmune(e) || Dist(e, a) > 6.0f)
                    continue;
                if (e->GetVictim() != a && e->GetTarget() != a->GetGUID())
                    continue;
                if (!best || Dist(bot, e) < Dist(bot, best))
                    best = e;
            }
            if (!best)
                continue;
            float const score = (100.0f - Hp(a)) + (isHealer ? 30.0f : 0.0f);
            if (score > vicScore)
            {
                vicScore = score;
                vic = a;
                mel = best;
            }
        }
        if (!mel)
            return false;
        // an enemy in our (or a teammate's) breakable CC next to it: Freeze / Nova / Cone damage would break it
        for (Player* e : c.enemies)
            if (e != mel && InBreakableCc(e) && Dist(e, mel) < 12.0f)
                return false;
        MageMem& m = MageOf(c);
        bool const wall = MageSpellWall(mel) || mel->HasAura(A_BLADESTORM);
        uint32 const nova = Rank(c, M_NOVA), df = Rank(c, M_DEEPFREEZE);

        // Deep Freeze on it while it is frozen (our Freeze / Nova, or Fingers of Frost) - the stun follows the root at
        // once: a root ends early under our team's damage, and the melee walks out of the 12 yd the old rule wanted
        // (Icebound Fortitude 48792 makes it stun-immune)
        if ((bits & 1u) && df && !OnCd(bot, df) && !wall && !mel->HasAura(48792) && MageFrozen(c, mel) &&
            BtPvp::DrAllows(mel, df) && Cast(c, mel, M_DEEPFREEZE, "deep freeze (peel)", true))
            return true;
        if (Rooted(mel) || wall || mel->HasAura(A_HOF))
            return false;
        bool const rootDr = nova && BtPvp::DrAllows(mel, nova);

        // the elemental's Freeze (off our GCD) - Deep Freeze comes on the next tick
        if ((bits & 1u) && rootDr && c.now - m.freezeMs > 1500)
            if (Creature* pet = WaterElemental(bot))
                if (pet->HasSpell(M_PET_FREEZE) && !pet->HasSpellCooldown(M_PET_FREEZE) && pet->GetDistance(mel) < 29.0f &&
                    pet->IsWithinLOSInMap(mel))
                {
                    m.freezeMs = c.now;
                    if (pet->HasUnitState(UNIT_STATE_CASTING))
                        pet->InterruptNonMeleeSpells(false);
                    if (BtPetCast(c, pet, mel->GetPositionX(), mel->GetPositionY(), mel->GetPositionZ(), M_PET_FREEZE, false) ==
                        SPELL_CAST_OK)
                    {
                        Act(c, vic == c.healer ? "elemental freeze (peel healer)" : "elemental freeze (peel)");
                        return true;
                    }
                }

        // walk-in Frost Nova for our healer
        if ((bits & 2u) && vic == c.healer && Hp(vic) < Pm(c, PRM_MAGE_PEEL_NOVA_HP) && rootDr && !OnCd(bot, nova) &&
            !Rooted(bot) && !Controlled(bot))
        {
            float const d = Dist(bot, mel);
            if (d <= 9.0f && Cast(c, bot, M_NOVA, "frost nova (peel healer)", true))
            {
                c.s->kiteUntil = c.now + 1500;
                return true;
            }
            // (not with another free melee on us, not out of a cast of ours)
            if (d > 9.0f && d <= 9.0f + Pm(c, PRM_MAGE_PEEL_WALK_YD) && (!onMe || onMe == mel) && !Casting(bot))
            {
                MoveTo(c, mel->GetPositionX(), mel->GetPositionY(), mel->GetPositionZ(), "walk-in nova (peel healer)");
                return true;
            }
        }

        // no root to give: slow it (Cone of Cold in reach, else Frostbolt when the cast is safe)
        if ((bits & 4u) && !Slowed(mel))
        {
            Creature* const pet = WaterElemental(bot);
            bool const freezeUp = pet && pet->HasSpell(M_PET_FREEZE) && !pet->HasSpellCooldown(M_PET_FREEZE);
            // (the Freeze above could not go out - LOS, pet range, cooldown, DR - or bit 1 is off; a Frost Nova for the
            // healer has already gone out above when bit 2 wanted it)
            if (!((bits & 1u) && freezeUp && rootDr && pet->GetDistance(mel) < 29.0f && pet->IsWithinLOSInMap(mel)))
            {
                if (Dist(bot, mel) <= 9.0f && Cast(c, mel, M_CONE, "cone of cold (peel ally)"))
                    return true;
                if (Dist(bot, mel) > 9.0f && MageCastOk(c, CastMsOf(c, M_FROSTBOLT)) &&
                    Cast(c, mel, M_FROSTBOLT, "frostbolt (peel slow)"))
                    return true;
            }
        }
        return false;
    }

    // mage.peel bit 16: a frozen melee (on us or on a teammate) gets Deep Freeze while the root is on
    bool MagePeelDfNow(Ctx& c, Player* e)
    {
        if (!(uint32(Pm(c, PRM_MAGE_PEEL)) & 16u) || !IsMeleeP(e) || e->HasAura(48792))
            return false;
        if (Dist(c.bot, e) <= 12.0f)
            return true;
        for (Player* a : c.allies)
            if (e->GetVictim() == a || e->GetTarget() == a->GetGUID())
                return true;
        return false;
    }

    // ------------------------------------------------------------------------------------------------
    // mage.team (TEAM3V3_PURE_BLUE_R1.md). Owner 3v3 parena_20261126_125121 (vs Disc + MM + Ret): Blue's Deep Freeze went
    // on the Ret at 40.8 s as a shatter, his Frost Nova at 50 s on their Disc - nothing was left when the Ret's Avenging
    // Wrath (65.6 s) killed Red at 68.7 s. 125445 (vs Arms + UH + HPal): Nova, Deep Freeze, Cheap Shot, Dismantle,
    // Kidney all went on the warrior, one Polymorph on the DK at 20.4 s, nothing on the ghoul; the DK + ghoul killed Pure
    // at 26 s.
    // The enemy to peel: one with a burst cooldown up (GuardBurst) hitting a teammate, else a free melee training our
    // healer while she is under pressure (2+ units on her - the ghoul counts).
    Player* MageTeamPeelTarget(Ctx& c, bool* burstOut = nullptr)
    {
        Player* bot = c.bot;
        Player* best = nullptr;
        int bestRank = 0;
        for (Player* e : c.enemies)
        {
            if (Controlled(e) || InBreakableCc(e) || DamageImmune(e) || IsHealerP(e))
                continue;
            Unit* v = e->GetVictim();
            Player* a = (v && v->GetTypeId() == TYPEID_PLAYER) ? v->ToPlayer() : nullptr;
            if (!a || a == bot || std::find(c.allies.begin(), c.allies.end(), a) == c.allies.end())
                continue;
            if (IsMeleeP(e) ? Dist(e, a) > 8.0f : Dist(e, a) > 40.0f)
                continue;
            int rank = 0;
            if (GuardBurst(e))
                rank = 2;
            else if (a == c.healer && IsMeleeP(e) && Dist(e, a) <= 6.0f && PressCount(c, a) >= 2)
                rank = 1;
            if (rank > bestRank || (rank && rank == bestRank && best && Dist(bot, e) < Dist(bot, best)))
            {
                best = e;
                bestRank = rank;
            }
        }
        if (burstOut)
            *burstOut = bestRank == 2;
        return best;
    }

    // mage.team bit 1: Deep Freeze (frozen / Fingers of Frost), else the elemental's Freeze (Deep Freeze next tick), else
    // Polymorph (no DoT on it, none of ours hitting it), else Frost Nova in reach
    bool MageTeamPeel(Ctx& c)
    {
        if (!(uint32(Pm(c, PRM_MAGE_TEAM)) & 1u) || c.world || c.enemies.size() < 2)
            return false;
        Player* bot = c.bot;
        bool burst = false;
        Player* e = MageTeamPeelTarget(c, &burst);
        if (!e || e->HasAura(A_BLADESTORM) || MageSpellWall(e))
            return false;
        for (Player* o : c.enemies)
            if (o != e && InBreakableCc(o) && Dist(o, e) < 12.0f)
                return false;
        MageMem& m = MageOf(c);
        uint32 const nova = Rank(c, M_NOVA), df = Rank(c, M_DEEPFREEZE);
        bool const inReach = Dist(bot, e) < 30.0f && Los(bot, e);
        if (df && !OnCd(bot, df) && inReach && !e->HasAura(48792) && MageFrozen(c, e) && BtPvp::DrAllows(e, df) &&
            Cast(c, e, M_DEEPFREEZE, burst ? "team: deep freeze (peel burst)" : "team: deep freeze (peel healer train)", true))
            return true;
        bool const rootOk = !Rooted(e) && !e->HasAura(A_HOF) && nova && BtPvp::DrAllows(e, nova);
        if (rootOk && df && !OnCd(bot, df) && !e->HasAura(48792) && c.now - m.freezeMs > 1500)
            if (Creature* pet = WaterElemental(bot))
                if (pet->HasSpell(M_PET_FREEZE) && !pet->HasSpellCooldown(M_PET_FREEZE) && pet->GetDistance(e) < 29.0f &&
                    pet->IsWithinLOSInMap(e))
                {
                    m.freezeMs = c.now;
                    if (pet->HasUnitState(UNIT_STATE_CASTING))
                        pet->InterruptNonMeleeSpells(false);
                    if (BtPetCast(c, pet, e->GetPositionX(), e->GetPositionY(), e->GetPositionZ(), M_PET_FREEZE, false) == SPELL_CAST_OK)
                    {
                        Act(c, burst ? "team: elemental freeze (peel burst)" : "team: elemental freeze (peel healer train)");
                        return true;
                    }
                }
        bool mateOn = false;
        for (Player* a : c.allies)
            if (a != bot && !IsHealerP(a) && a->GetVictim() == e)
                mateOn = true;
        if (!mateOn && inReach && Rank(c, M_POLY) && c.now - m.polyMs > 2000 && !BtPvp::HasDamageOverTime(e) &&
            BtPvp::DrAllows(e, Rank(c, M_POLY)) && (MageCastOk(c, CastMsOf(c, M_POLY)) || MageTurret(c)) &&
            Cast(c, e, M_POLY, burst ? "team: polymorph (peel burst)" : "team: polymorph (peel healer train)"))
        {
            m.polyMs = c.now;
            return true;
        }
        if (rootOk && !OnCd(bot, nova) && Dist(bot, e) <= 9.0f && Cast(c, bot, M_NOVA, "team: frost nova (peel)", true))
        {
            c.s->kiteUntil = c.now + 1500;
            return true;
        }
        return false;
    }

    // mage.team bit 2: a teammate (not us) has an enemy melee on it under pressure - Deep Freeze stays for the peel
    bool MageDfReserve(Ctx& c, Unit* t)
    {
        if (!(uint32(Pm(c, PRM_MAGE_TEAM)) & 2u) || c.world || c.enemies.size() < 2)
            return false;
        if (t && t->GetTypeId() == TYPEID_PLAYER && Hp(t) < 25.0f)
            return false;
        // the peel target itself is never held back
        if (t && t->GetTypeId() == TYPEID_PLAYER && MageTeamPeelTarget(c) == t->ToPlayer())
            return false;
        for (Player* a : c.allies)
        {
            if (a == c.bot)
                continue;
            Player* mel = nullptr;
            int const n = PressCount(c, a, &mel);
            if (mel && (n >= 2 || Hp(a) < 70.0f))
                return mel != t;
        }
        return false;
    }

    // Shared mage reflexes, run as the ranged layer's Maintain hook every tick (also while casting). true = done
    // for this tick (used the GCD, or a cast in flight that should go on).
    bool MageReflexes(Ctx& c, Player* tgt, Player* onMe, float mana, MageFlavor const& fl)
    {
        Player* bot = c.bot;
        MageMem& m = MageOf(c);
        float hp = Hp(bot);
        bool iceBlock = bot->HasAura(M_ICEBLOCK);
        int attackers = 0;
        for (Player* e : c.enemies)
            if (!Controlled(e) && (e->GetVictim() == bot || (e->GetTarget() == bot->GetGUID() && !IsMeleeP(e))))
                ++attackers;
        bool attacked = attackers > 0 || onMe;

        // Ice Block: hold it while something still hits us and it has time left; cancel it once the melee is
        // controlled / gone and a few seconds passed (cooldowns ticked), or at its last half second
        if (iceBlock)
        {
            Aura* ib = bot->GetAura(M_ICEBLOCK);
            int32 left = ib ? ib->GetDuration() : 0;
            Player* closeBy = MeleeOn(c, bot, 10.0f);
            // hotfix 2026-11-18 (owner): a duel vs a rogue / cat druid - a 10 s block lets it drop combat (~6 s) and re-stealth,
            // so the block ends after mage.iceblock_stealth_ms (5 s) at the latest
            uint32 const ibMax = uint32(Pm(c, PRM_MAGE_IB_STEALTH_MS));
            Unit* duelOpp = bot->duel ? bot->duel->Opponent : nullptr;
            if (ib && ibMax && duelOpp && (duelOpp->getClass() == CLASS_ROGUE || duelOpp->getClass() == CLASS_DRUID) &&
                ib->GetMaxDuration() - ib->GetDuration() >= int32(ibMax))
            {
                bot->RemoveAura(M_ICEBLOCK);
                Act(c, "cancel ice block (duel vs stealth class)");
            }
            else if (ib && left < 8000 && !closeBy && attackers == 0)
            {
                bot->RemoveAura(M_ICEBLOCK);
                Act(c, "cancel ice block (safe)");
            }
            // MF_BLOCK: Frost Nova is back - out and root the melee that waits on us, not 10 s of its cooldowns ticking
            else if (ib && left < 7000 && closeBy && MageFv(c, MF_BLOCK) && Rank(c, M_NOVA) && !OnCd(bot, Rank(c, M_NOVA)) &&
                     !closeBy->HasAura(A_HOF) && !closeBy->HasAura(A_BLADESTORM) && !MageSpellWall(closeBy) &&
                     BtPvp::DrAllows(closeBy, Rank(c, M_NOVA)))
            {
                bot->RemoveAura(M_ICEBLOCK);
                Act(c, "cancel ice block (nova ready)");
            }
            else
                return true;
        }

        if (MageIceExit(c, attacked))
            return true;

        // cast in flight ------------------------------------------------------------------------------
        if (Spell* cs = CastingNow(bot))
        {
            int32 left = cs->GetCastTimeRemaining();
            bool bait = cs->GetSpellInfo()->GetSchoolMask() != fl.mainSchool && cs->GetSpellInfo()->Id != Rank(c, M_POLY);
            if (!bait && left > 200 && KickThreat(c, uint32(left)) && !KickRespectAllows(c))
            {
                bot->InterruptSpell(CURRENT_GENERIC_SPELL);
                Act(c, "cancel cast (interrupt threat)");
            }
            else if (KickRespectOn(c) && KickRespectGate(c) && MageTurret(c))
                return true;  // mage.kick_respect: bait / Frostbolt under the melee goes on
            else if (Rooted(bot) || BtPvp::IsCcSpell(cs->GetSpellInfo()) || MeleeEta(c) > float(left) / 1000.0f ||
                     (MageFv(c, MF_CAST) && (left <= 1200 || MageTurret(c))) || (MageFv(c, MF_OPEN) && left <= 1200))
            {
                // emergencies stay possible (Ice Block interrupts our own cast)
                if (hp < (MageFv(c, MF_BLOCK) ? 28.0f : 20.0f) && attacked && !bot->HasAura(MA_HYPOTHERMIA) && Cast(c, bot, M_ICEBLOCK, "ice block (low)", true))
                    return true;
                return true;  // it lands before the melee: keep standing
            }
            else
            {
                // the melee arrives first: drop it now so Nova / Blink / the kite can go out this tick
                bot->InterruptSpell(CURRENT_GENERIC_SPELL);
                Act(c, "cancel cast (melee arrives)");
            }
        }
        if (Spell* ch = bot->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
        {
            uint32 cid = ch->GetSpellInfo()->Id;
            bool evoc = sSpellMgr->GetFirstSpellInChain(cid) == M_EVOC;
            if ((evoc && (MeleeEta(c) < 1.0f || InterruptThreat(c, 800))) ||
                (!evoc && (MeleeEta(c) < 0.6f || InterruptThreat(c, 600))))
            {
                bot->InterruptSpell(CURRENT_CHANNELED_SPELL);
                Act(c, evoc ? "cancel evocation (threat)" : "cancel channel (threat)");
            }
            else
                return true;
        }

        // emergencies (off the GCD / instant) ---------------------------------------------------------------
        float blockHp = 22.0f;
        if (MageFv(c, MF_BLOCK))
        {
            // MF_BLOCK: 22% is one global from dead under a melee (Ice Block 0.03-0.16 per duel on the bench, never on
            // live): 30%, and 40% with a free melee on us while Frost Nova and Blink are both down
            blockHp = 30.0f;
            Player* on = MeleeOn(c, bot, 6.0f);
            if (on && !Rooted(on) && OnCd(bot, Rank(c, M_NOVA)) && OnCd(bot, Rank(c, M_BLINK)))
                blockHp = 40.0f;
        }
        if (hp < blockHp && attacked && !bot->HasAura(MA_HYPOTHERMIA) &&
            Cast(c, bot, M_ICEBLOCK, blockHp > 22.0f ? "ice block (pressed)" : "ice block (low)"))
            return true;
        // Cold Snap: the frost cooldowns are spent and we are pressed (Nova + Barrier down), or Ice Block is needed
        // again after Hypothermia ended
        uint32 nova = Rank(c, M_NOVA), barrier = Rank(c, M_BARRIER), block = Rank(c, M_ICEBLOCK);
        if (Rank(c, M_COLDSNAP) && Ready(c, Rank(c, M_COLDSNAP)))
        {
            bool spent = OnCd(bot, nova) && (!barrier || OnCd(bot, barrier)) && (onMe || hp < 50.0f);
            bool blockAgain = block && OnCd(bot, block) && !bot->HasAura(MA_HYPOTHERMIA) && hp < 35.0f && attacked;
            char const* snapWhy = blockAgain ? "cold snap (ice block)" : "cold snap (frost cds)";
            // mage.coldsnap_hold (owner: Ice Block -> Cold Snap -> Ice Block). Before: "frost cds" fired at the first Frost
            // Nova of the fight at full health (2v2 vs Arms + Disc: Cold Snap inside the first 40 s of every match, 0.94
            // Ice Blocks per match, never a second one). Now nothing while the first Ice Block is unused (it comes by
            // itself when we are low); once it is spent, Cold Snap follows as soon as we are pressed again - Frost Nova
            // and Ice Barrier are back at once, the second Ice Block when Hypothermia ends.
            if (block && Pm(c, PRM_MAGE_COLDSNAP_HOLD) > 0.5f)
            {
                spent = false;
                blockAgain = OnCd(bot, block) && attacked &&
                             (hp < 50.0f || (onMe && OnCd(bot, nova) && (!barrier || OnCd(bot, barrier))));
                snapWhy = "cold snap (after ice block)";
            }
            if ((spent || blockAgain) && Cast(c, bot, M_COLDSNAP, snapWhy))
                return true;
        }
        RacialSustain(c, attacked);

        // Blink out of roots (a root is not a hard control: the role tick runs), and away from a free melee once
        // Frost Nova is spent
        // mage.peel_first (owner 2026-11-16, live mage Blinked away instead of fighting): with a melee on us and Nova
        // down, the instant peels (Dragon's Breath, Cone of Cold) go out before Blink.
        // mage.root_blink_melee: Blink out of a root only with a melee near (not under ranged fire). Off: in the wb2a
        // A/B (both parts together) MM hunter world rounds went 1-31 / 2-30 -> 0-32 / 0-32 (Frost / Fire).
        bool const peelFirst = Pm(c, PRM_MAGE_PEEL_FIRST) >= 0.5f;
        bool const rootBlinkMelee = Pm(c, PRM_MAGE_ROOT_BLINK_MELEE) >= 0.5f;
        if (Rooted(bot) && !Controlled(bot) && c.now - m.blinkMs > 1000)
        {
            Player* threat = MeleeOn(c, bot, 12.0f);
            if ((threat || (!rootBlinkMelee && attacked && hp < 60.0f)) &&
                MageBlinkAway(c, threat ? threat : onMe, "blink (out of root)"))
                return true;
        }

        // mage.peel bit 16, Nova -> Deep Freeze (Mac 3v3 RMP vs double melee 2026-11-27: 3.0 Novas, 0.5 Deep Freezes
        // inside 3 s of one per match - the kite went first and the Feral shifted / the rogue Cloaked out of the root).
        // A frozen free melee within 12 yd, on us or a teammate, gets the stun at once, before the kite.
        if ((uint32(Pm(c, PRM_MAGE_PEEL)) & 16u) && Rank(c, M_DEEPFREEZE) && !OnCd(bot, Rank(c, M_DEEPFREEZE)))
        {
            Player* frozen = nullptr;
            for (Player* e : c.enemies)
                if (IsMeleeP(e) && TargetFrozen(e) && !InBreakableCc(e) && !DamageImmune(e) && !e->HasAura(48792) &&
                    !e->HasAura(A_BLADESTORM) && Dist(bot, e) <= 12.0f && Los(bot, e) && MagePeelDfNow(c, e) &&
                    BtPvp::DrAllows(e, Rank(c, M_DEEPFREEZE)) && (!frozen || e == onMe || Dist(bot, e) < Dist(bot, frozen)))
                    frozen = e;
            if (frozen && Cast(c, frozen, M_DEEPFREEZE, "deep freeze (after nova)"))
                return true;
        }
        // Frost Nova: any free enemy within its radius - a melee for the kite, a caster for the shatter combo (not one in
        // our breakable CC: the damage breaks it)
        Player* closeMelee = nullptr;
        for (Player* e : c.enemies)
            if (!Controlled(e) && !Rooted(e) && !InBreakableCc(e) && Dist(bot, e) <= 9.0f &&
                (!closeMelee || Dist(bot, e) < Dist(bot, closeMelee)))
                closeMelee = e;
        bool const vImmune = MageFv(c, MF_IMMUNE);
        if (closeMelee && !closeMelee->HasAura(A_HOF) && !closeMelee->HasAura(A_BLADESTORM) && !PhysImmune(closeMelee) && BtPvp::DrAllows(closeMelee, nova) &&
            !(vImmune && MageSpellWall(closeMelee)) && Cast(c, bot, M_NOVA, "frost nova"))
        {
            c.s->kiteUntil = c.now + 1500;
            return true;
        }
        // mage.peel bits 1 / 2 / 4: a melee on a pressed teammate (our healer first) - before the elemental's Freeze goes
        // to the enemy healer or the damage target
        if (MagePeel(c, onMe))
            return true;
        // mage.team bit 1 (TEAM3V3_PURE_BLUE_R1): the enemy bursting on a teammate / training our pressed healer
        if (MageTeamPeel(c))
            return true;
        // mage.team_cc bit 2: Freeze the free enemy healer when Deep Freeze is ready for it (the Deep Freeze follows
        // below: 5 s without dispels and heals). While that is possible the Freeze is not spent on the damage target,
        // unless we need the peel (below 50%).
        uint32 const teamCc = uint32(Pm(c, PRM_MAGE_TEAM_CC));
        Player* const ccHealer = teamCc ? MageCcHealer(c, tgt) : nullptr;
        bool holdFreeze = false;
        if ((teamCc & 2) && ccHealer && Rank(c, M_DEEPFREEZE) && !OnCd(bot, Rank(c, M_DEEPFREEZE)) && !TargetFrozen(ccHealer) &&
            BtPvp::DrAllows(ccHealer, Rank(c, M_DEEPFREEZE)) && BtPvp::DrAllows(ccHealer, nova))
            if (Creature* pet = WaterElemental(bot, true))
                if (pet->HasSpell(M_PET_FREEZE) && !pet->HasSpellCooldown(M_PET_FREEZE) && pet->GetDistance(ccHealer) < 40.0f)
                {
                    holdFreeze = hp >= 50.0f;
                    if (c.now - m.freezeMs > 1500 && Dist(bot, ccHealer) < 30.0f && Los(bot, ccHealer) &&
                        pet->GetDistance(ccHealer) < 29.0f && pet->IsWithinLOSInMap(ccHealer))
                    {
                        m.freezeMs = c.now;
                        if (pet->HasUnitState(UNIT_STATE_CASTING))
                            pet->InterruptNonMeleeSpells(false);  // (a Waterbolt in progress)
                        if (BtPetCast(c, pet, ccHealer->GetPositionX(), ccHealer->GetPositionY(), ccHealer->GetPositionZ(),
                                           M_PET_FREEZE, false) == SPELL_CAST_OK)
                            Act(c, "elemental freeze (enemy healer)");
                    }
                }
        // MF_PET: the elemental fights the damage target (as a guardian it only follows its own aggro; the glyphed pet
        // is ordered by the layer's PetAttack), and Freezes it at range: 8 s of shatter casts, the melee never arrives.
        // Not on a target in Frost Nova reach while Nova is ready (Nova first), not into a root / control already on it.
        if (MageFv(c, MF_PET) && tgt && !InBreakableCc(tgt) && !DamageImmune(tgt))
            if (Creature* pet = WaterElemental(bot, true))
            {
                // (owner 3v3 parena_20261127_121645: the elemental chain-cast Waterbolt on the warlock all match while
                // Red and Blue were on the rogue - it starts the next cast in the same tick, so "not casting" never
                // held. A cast on another unit is cut and the pet switches.)
                Spell* pcs = pet->GetCurrentSpell(CURRENT_GENERIC_SPELL);
                bool const wrongCast = pcs && pcs->m_targets.GetUnitTarget() && pcs->m_targets.GetUnitTarget() != tgt &&
                                       pcs->GetSpellInfo()->Id != M_PET_FREEZE;
                if (pet->GetEntry() == 510 && pet->GetVictim() != tgt && pet->AI() && c.now - m.petMs > 1000 &&
                    (!pet->HasUnitState(UNIT_STATE_CASTING) || wrongCast) && pet->IsWithinDistInMap(tgt, 60.0f))
                {
                    if (wrongCast)
                        pet->InterruptNonMeleeSpells(false);
                    m.petMs = c.now;
                    pet->AI()->AttackStart(tgt);
                }
                if (!holdFreeze && c.now - m.freezeMs > 1500 && pet->HasSpell(M_PET_FREEZE) && !pet->HasSpellCooldown(M_PET_FREEZE) &&
                    !Controlled(tgt) && !Rooted(tgt) && !TargetFrozen(tgt) && !tgt->HasAura(A_HOF) && !tgt->HasAura(A_BLADESTORM) &&
                    !PhysImmune(tgt) && !MageSpellWall(tgt) && BtPvp::DrAllows(tgt, nova) &&
                    (Dist(bot, tgt) > 9.0f || OnCd(bot, nova)) && Dist(bot, tgt) < 36.0f && pet->GetDistance(tgt) < 29.0f &&
                    pet->IsWithinLOSInMap(tgt))
                {
                    m.freezeMs = c.now;
                    if (BtPetCast(c, pet, tgt->GetPositionX(), tgt->GetPositionY(), tgt->GetPositionZ(), M_PET_FREEZE, false) ==
                        SPELL_CAST_OK)
                        Act(c, "elemental freeze (target)");
                }
            }
        // water elemental Freeze on a free melee near us when Nova is down
        if (!holdFreeze && closeMelee && OnCd(bot, nova) && c.now - m.freezeMs > 1500 && !(vImmune && MageSpellWall(closeMelee)))
            if (Creature* pet = WaterElemental(bot))
                if (pet->HasSpell(M_PET_FREEZE) && !pet->HasSpellCooldown(M_PET_FREEZE) &&
                    pet->GetDistance(closeMelee) < 29.0f && pet->IsWithinLOSInMap(closeMelee) &&
                    BtPvp::DrAllows(closeMelee, nova))
                {
                    m.freezeMs = c.now;
                    if (BtPetCast(c, pet, closeMelee->GetPositionX(), closeMelee->GetPositionY(), closeMelee->GetPositionZ(),
                                       M_PET_FREEZE, false) == SPELL_CAST_OK)
                    {
                        Act(c, "elemental freeze");
                        c.s->kiteUntil = c.now + 1500;
                    }
                }
        // peel_first: Nova down and a free melee on us - Dragon's Breath (Fire), then Cone of Cold, before any Blink
        // (a melee class only; vs the MM hunter it never fired in the A/B: no Dragon's Breath / Cone in either arm)
        if (peelFirst && onMe && IsMeleeP(onMe) && !Rooted(bot) && Dist(bot, onMe) <= 8.0f && !Controlled(onMe) &&
            !Rooted(onMe) && OnCd(bot, nova) && !InBreakableCc(onMe) && !onMe->HasAura(A_BLADESTORM) && !PhysImmune(onMe))
        {
            if (Rank(c, M_DRAGONS) && BtPvp::DrAllows(onMe, Rank(c, M_DRAGONS)) &&
                Cast(c, onMe, M_DRAGONS, "dragon's breath (peel)"))
            {
                c.s->kiteUntil = c.now + 2500;
                return true;
            }
            if (!Slowed(onMe) && !onMe->HasAura(A_HOF) && Cast(c, onMe, M_CONE, "cone of cold (peel)"))
            {
                c.s->kiteUntil = c.now + 1500;
                return true;
            }
        }
        // MF_WINDOW: snared (Crippling Poison, Hamstring, Chains) next to a melee held by our root - it still hits us and
        // the walk out of its reach takes most of the root: Blink
        if (MageFv(c, MF_WINDOW) && !Rooted(bot) && Slowed(bot) && c.now - m.blinkMs > 3000)
            for (Player* e : c.enemies)
                if (IsMeleeP(e) && !Controlled(e) && Rooted(e) && RootLeft(e) > 2500 && Dist(bot, e) <= 6.0f &&
                    MageBlinkAway(c, e, "blink (out of a rooted melee's reach)"))
                    return true;
        // Blink away from a free melee on us when Nova is down (not right after a Nova / another Blink)
        if (onMe && !Rooted(bot) && Dist(bot, onMe) <= 6.0f && !Controlled(onMe) && !Rooted(onMe) && OnCd(bot, nova) &&
            c.now - m.blinkMs > 3000 && (hp < 85.0f || Slowed(bot)) && MageBlinkAway(c, onMe, "blink (melee on us)"))
            return true;

        // Deep Freeze: a frozen melee whose root is about to end / on a frozen kill target in the kill window
        if (Rank(c, M_DEEPFREEZE))
            for (Player* e : c.enemies)
            {
                if (!TargetFrozen(e) || InBreakableCc(e) || DamageImmune(e) || (vImmune && MageSpellWall(e)))
                    continue;
                // (mage.peel bit 16: at once while the root is on - owner 3v3 16:27: 7 Frost Novas, 1 Deep Freeze; the
                // root ends early under our team's damage and the kite takes us beyond 12 yd before it is "about to end")
                bool meleeNear = IsMeleeP(e) && ((Dist(bot, e) <= 12.0f && RootLeft(e) < 3000) || MagePeelDfNow(c, e));
                bool killWin = e == tgt && Hp(e) < 45.0f && !MageDfReserve(c, e);  // (mage.team bit 2: kept for the peel)
                // mage.team_cc bit 2: the frozen enemy healer (our Freeze, a Frost Nova) - 5 s without dispels and heals
                bool healerWin = (teamCc & 2) && e == ccHealer;
                if ((meleeNear || killWin || healerWin) && BtPvp::DrAllows(e, Rank(c, M_DEEPFREEZE)) &&
                    Cast(c, e, M_DEEPFREEZE, healerWin ? "deep freeze (enemy healer)" : (meleeNear ? "deep freeze (frozen melee)" : "deep freeze (kill window)")))
                    return true;
            }

        // mage.vs_healer MVH_RANGE: the last enemy is a healer next to us (Hammer of Justice / Judgement reach 10 yd) and our
        // slow / root holds it: open the gap to ~16 yd before the next cast
        if (Player* lh = MageLoneHealer(c, MVH_RANGE))
        {
            float d = Dist(bot, lh);
            float x, y, z;
            // (only while its Hammer of Justice is ready by what we saw: bench hs1 kited at any time - Frostbolts 4.7 per
            // minute vs 11.4 without the bit)
            bool hojUp = lh->getClass() != CLASS_PALADIN || SeenCdLeft(lh, 853) == 0;
            if (d < 10.5f && hojUp && !Casting(bot) && !Rooted(bot) && !Controlled(bot) && !Controlled(lh) && !InBreakableCc(lh) &&
                Slowed(lh) && AwayPoint(c, lh, 16.0f - d, nullptr, x, y, z))
            {
                MoveTo(c, x, y, z, "kite (last enemy healer)");
                return true;
            }
        }
        // mage.vs_healer MVH_STEAL: Divine Plea / Sacred Shield / Hands off the last enemy healer at any mana
        if (Player* lh = MageLoneHealer(c, MVH_STEAL))
            if (mana > 8.0f && c.now - m.stealMs > 6000 && Dist(bot, lh) < 30.0f && Los(bot, lh) && !InBreakableCc(lh) &&
                MageHealerStealWorth(lh, Hp(lh) < 50.0f) && Cast(c, lh, M_STEAL, "spellsteal (last enemy healer)"))
            {
                m.stealMs = c.now;
                return true;
            }

        // Mirror Image: pressed (two on us, or low with an attacker) - the images pull targets / damage
        if (attacked && (attackers >= 2 || hp < 55.0f) && Cast(c, bot, M_MIRROR, "mirror image"))
            return true;
        // Ice Barrier: up whenever attacked (and before the fight's first hit)
        if (barrier && !bot->HasAura(barrier) && (attacked || hp < 95.0f || MeleeEta(c) < 4.0f) &&
            Cast(c, bot, M_BARRIER, "ice barrier"))
            return true;
        // Mana Shield vs physical damage once the Barrier is down (the old Frost mage vs MM hunter: ~3 per duel, 7-25; brain
        // none, 6-26) - not while a Barrier still absorbs, and only with mana to spare
        // (mage.mana_eco bit 1: not with a healer of ours alive - its mana is cheaper than ours - and not below 60% mana.
        // 2v2 vs Arms + Disc: 0.95 Mana Shields per match, the mage at 9% mana from 40 s on with 0.2 Frostbolts cast)
        bool const ecoShield = (uint32(Pm(c, PRM_MAGE_MANA_ECO)) & 1) && ((c.healer && c.healer != bot) || mana < 60.0f);
        if (!ecoShield && (!barrier || !bot->HasAura(barrier)) && attacked && hp < 80.0f && mana > 45.0f && !bot->HasAuraType(SPELL_AURA_MANA_SHIELD))
            for (Player* e : c.enemies)
                if ((e->getClass() == CLASS_HUNTER || IsMeleeP(e)) && (e->GetVictim() == bot || e->GetTarget() == bot->GetGUID()) &&
                    Cast(c, bot, 1463, "mana shield"))
                    return true;

        // Peel for our healer: Polymorph the melee on it when the healer is low (DR, no DoT on it)
        if (c.healer && c.healer != bot)
            if (Player* oh = MeleeOn(c, c.healer, 6.0f))
                if (Hp(c.healer) < 50.0f && !InBreakableCc(oh) && !BtPvp::HasDamageOverTime(oh) &&
                    BtPvp::DrAllows(oh, Rank(c, M_POLY)) && MageCastOk(c, CastMsOf(c, M_POLY)) &&
                    Cast(c, oh, M_POLY, "polymorph (peel for healer)"))
                {
                    m.polyMs = c.now;
                    return true;
                }

        // Polymorph ------------------------------------------------------------------------------------------
        uint32 polyMs = CastMsOf(c, M_POLY);
        // (mage.team_cc bit 1: also from the stand-and-cast position under a melee, MF_CAST)
        if (Rank(c, M_POLY) && c.now - m.polyMs > 2000 && (MageCastOk(c, polyMs) || ((teamCc & 1) && MageTurret(c))))
        {
            Player* polyT = nullptr;
            char const* why = nullptr;
            if (c.enemies.size() >= 2)
            {
                // team fight: the enemy healer (or the other enemy) while the kill target is low
                for (Player* e : c.enemies)
                    if (e != tgt && tgt && Hp(tgt) < 50.0f && (IsHealerP(e) || !polyT))
                    {
                        polyT = e;
                        why = "polymorph (kill window)";
                    }
                // mage.team_cc bit 1: the free enemy healer at any time - while it is a sheep nothing dispels our roots
                // off its partner and nothing heals it (not a low healer: Polymorph heals its target)
                if (!polyT && (teamCc & 1) && ccHealer && Hp(ccHealer) > 35.0f)
                {
                    polyT = ccHealer;
                    why = "polymorph (enemy healer)";
                }
            }
            else if (c.enemies.size() == 1)
            {
                // duel: buy time to reset - out of mana (then Evocation), or low with our tools down
                Player* e = c.enemies[0];
                // never against a healer: Polymorph heals its target fast and the healer tops up meanwhile (v2: 36
                // polys in 40 duels vs Disc, 27 draws)
                // (Polymorph heals its target: never on a low one - v5 healed a 5% warrior to full and timed out)
                bool oom = !IsHealerP(e) && Hp(e) > 60.0f && mana < 25.0f && Rank(c, M_EVOC) && !OnCd(bot, Rank(c, M_EVOC));
                bool reset = !IsHealerP(e) && hp < 40.0f && Hp(e) > 70.0f && OnCd(bot, nova);
                // mage.vs_healer MVH_EVO: the last enemy is a healer and we run dry - the sheep is the Evocation window
                // (a healer tops up anyway; the duel rule above was against Polymorph as a mere delay)
                bool healerEvo = MageLoneHealer(c, MVH_EVO) == e && mana < Pm(c, PRM_MAGE_VSH_MANA) && Rank(c, M_EVOC) &&
                                 !OnCd(bot, Rank(c, M_EVOC));
                if ((oom || reset || healerEvo) && (Dist(bot, e) > 8.0f || Controlled(e) || Rooted(e)))
                {
                    polyT = e;
                    why = healerEvo ? "polymorph (evocation, last healer)" : (oom ? "polymorph (evocation)" : "polymorph (reset)");
                }
            }
            if (polyT && !InBreakableCc(polyT) && !Controlled(polyT) && !BtPvp::HasDamageOverTime(polyT) &&
                BtPvp::DrAllows(polyT, Rank(c, M_POLY)) && Dist(bot, polyT) < 30.0f && Los(bot, polyT) &&
                Cast(c, polyT, M_POLY, why))
            {
                m.polyMs = c.now;
                return true;
            }
        }

        // Burst when the target is in reach and nobody can steal / purge it right now (off the GCD)
        if (!onMe && !Rooted(bot) && tgt && !InBreakableCc(tgt) && !DamageImmune(tgt) && Dist(bot, tgt) <= 30.0f &&
            Los(bot, tgt) && !BuffStealerUp(c) &&
            // (MF_STEALTH: not at a rogue / cat that has not fought yet - it stealths the next moment and the 20 s are gone)
            !(MageFv(c, MF_STEALTH) && (tgt->getClass() == CLASS_ROGUE || tgt->getClass() == CLASS_DRUID) && !tgt->IsInCombat()))
            for (uint32 b : {M_VEINS, M_COMBUST, M_APOWER})
                if (Rank(c, b) && !bot->HasAura(Rank(c, b)) &&
                    Cast(c, bot, b, b == M_VEINS ? "icy veins" : (b == M_COMBUST ? "combustion" : "arcane power"), true))
                    break;
        // Mirror Image as damage vs a ranged target (the old mage opens with it: its images out-damaged our Frostbolts
        // into Ice Barrier in the mirror, casters9 0-9 with 7 draws); vs a melee it stays a defensive
        if (!onMe && tgt && !IsMeleeP(tgt) && !InBreakableCc(tgt) && !DamageImmune(tgt) && Dist(bot, tgt) <= 30.0f &&
            Los(bot, tgt) && Cast(c, bot, M_MIRROR, "mirror image (offense)"))
            return true;

        // mana gem (off the GCD)
        if (mana < 45.0f)
            for (uint32 entry : {33312u, 22044u, 8008u, 8007u, 5513u, 5514u})
                if (Item* gem = bot->GetItemByEntry(entry))
                {
                    // (3v3 validate 2026-11-25: 0 uses in 83 jobs - the gems keep their use spell in slot 2, e.g.
                    // Mana Sapphire 33312 spellid_1 = 0, spellid_2 = 42987; take the first on-use spell instead of slot 1)
                    int32 gsId = 0;
                    for (_Spell const& gs : gem->GetTemplate()->Spells)
                        if (gs.SpellId > 0 && gs.SpellTrigger == ITEM_SPELLTRIGGER_ON_USE)
                        {
                            gsId = gs.SpellId;
                            break;
                        }
                    if (gsId > 0 && !bot->HasSpellCooldown(gsId) &&
                        bot->CastSpell(bot, gsId, false, gem) == SPELL_CAST_OK)
                        Act(c, "mana gem");
                    break;
                }

        // Evocation: low mana (glyphed: also health) while nothing can reach / interrupt us for a while
        uint32 evoc = Rank(c, M_EVOC);
        // (not while something shoots at us: casters43 world vs MM hunter channelled Evocation 29x per 32 rounds under fire, 1-31)
        // (mage.vs_healer MVH_EVO: also below mage.vsh_mana while the last enemy healer sits in our sheep)
        Player* const evoSheep = MageLoneHealer(c, MVH_EVO);
        bool const evoWin = evoSheep && InBreakableCc(evoSheep) && mana < Pm(c, PRM_MAGE_VSH_MANA);
        if (evoc && (mana < 22.0f || (hp < 40.0f && mana < 60.0f) || evoWin) && (attackers == 0 || mana < 8.0f) && !OnCd(bot, evoc) && MeleeEta(c) > 4.0f &&
            !InterruptThreat(c, 4000) && Cast(c, bot, M_EVOC, "evocation"))
        {
            m.evocMs = c.now;
            return true;
        }

        // Frost / Fire Ward vs an enemy caster of that school on us (shared cooldown)
        if (!onMe)
            for (Player* e : c.enemies)
            {
                if (IsMeleeP(e) && e->getClass() != CLASS_DEATH_KNIGHT)
                    continue;
                uint8 tab = AiFactory::GetPlayerSpecTab(e);
                bool frost = (e->getClass() == CLASS_MAGE && tab == 2) || e->getClass() == CLASS_DEATH_KNIGHT;
                bool fire = (e->getClass() == CLASS_MAGE && tab == 1) || (e->getClass() == CLASS_WARLOCK && tab == 2);
                uint32 ward = frost ? M_FROSTWARD : (fire ? M_FIREWARD : 0);
                if (ward && Rank(c, ward) && !bot->HasAura(Rank(c, ward)) && (e->GetTarget() == bot->GetGUID() || e->GetVictim() == bot) &&
                    Cast(c, bot, ward, frost ? "frost ward" : "fire ward"))
                    return true;
            }
        // Spellsteal / Remove Curse / armor / elemental (healthy enough, nothing urgent)
        // (cheap buffs - shields, HoTs - are not worth the 20% mana: v1 stole a Disc's PW:S / Renew 20x per duel and went OOM)
        // (casters16: Fire vs Frost stole 6x per duel - 120% of its mana - and ended on the wand: 50% mana, 8 s apart)
        if (mana > 50.0f && !onMe && c.now - m.stealMs > 8000)
            for (Player* e : c.enemies)
                if (Dist(bot, e) < 30.0f && Los(bot, e) && !InBreakableCc(e) && StealWorth(e, false, DispMust(c)) && Cast(c, e, M_STEAL, "spellsteal"))
                {
                    m.stealMs = c.now;
                    return true;
                }
        if (!onMe)
            for (auto const& kv : bot->GetAppliedAuras())
                if (!kv.second->IsPositive() && kv.second->GetBase()->GetSpellInfo()->Dispel == DISPEL_CURSE)
                {
                    if (Cast(c, bot, M_REMOVECURSE, "remove curse self"))
                        return true;
                    break;
                }
        if (!onMe && !MageArmorUp(bot))
        {
            bool meleeTeam = false;
            for (Player* e : c.enemies)
                if (IsMeleeP(e))
                    meleeTeam = true;
            uint32 want = meleeTeam ? fl.armorMelee : fl.armorCaster;
            if ((Rank(c, want) && Cast(c, bot, want, "armor")) || Cast(c, bot, M_MOLTEN, "molten armor"))
                return true;
        }
        // mage.mana_eco bit 4 (owner 3v3 2026-11-25: 0 mana gems used in 5 matches - none in the bags): conjure one out
        // of combat (arena preparation), so the "mana gem" rule above has something to use
        if ((uint32(Pm(c, PRM_MAGE_MANA_ECO)) & 4u) && !bot->IsInCombat() && Rank(c, M_CONJURE_GEM))
        {
            bool have = false;
            for (uint32 entry : {33312u, 22044u, 8008u, 8007u, 5513u, 5514u})
                if (bot->GetItemByEntry(entry))
                    have = true;
            if (!have && Cast(c, bot, M_CONJURE_GEM, "conjure mana gem"))
                return true;
        }
        return false;
    }

    // ------------------------------------------------------------------------------------------------
    // Frost
    // ------------------------------------------------------------------------------------------------
    MageFlavor const FLAVOR_FROST = {SPELL_SCHOOL_MASK_FROST, M_FIREBALL, M_ICEARMOR, M_MOLTEN};

    bool FrostRotation(Ctx& c, Unit* t, float mana, bool moving);

    // MF_STEALTH: no enemy in sight and one of them is in stealth (a duel opponent before its opener, anyone after a
    // Vanish). Before: the mage stood and waited for the Cheap Shot (replays: "state Approach" until the stun). Now Ice
    // Barrier, Frost Nova when it vanished right next to us, then Arcane Explosion pulses (10 yd, instant) while it can be
    // in reach - area damage breaks stealth. At most 6 pulses per stealth episode, none below 30% mana.
    bool MageStealthGuard(Ctx& c)
    {
        Player* bot = c.bot;
        MageMem& m = MageOf(c);
        if (Casting(bot))
            return false;
        bool known = false, any = false, inReach = false, adjacent = false;
        for (Ctx::Ghost const& g : c.hidden)
        {
            // (not a druid: against a Feral the variant is off altogether, see MageDruidMelee - in Prowl it is not in
            // c.enemies, so that check does not see it)
            if (!g.p || !g.p->IsAlive() || !g.p->HasStealthAura() || g.age > 12000 || g.p->getClass() == CLASS_DRUID)
                continue;
            any = known = true;
            float const d = bot->GetDistance(g.x, g.y, g.z);
            // it can have walked since (stealth speed, Sprint)
            if (d <= 10.0f + 9.0f * float(g.age) / 1000.0f)
                inReach = true;
            if (d <= 8.0f && g.age < 1200)
                adjacent = true;
        }
        if (!known && bot->duel && bot->duel->Opponent && bot->duel->Opponent->IsAlive() &&
            bot->duel->Opponent->HasStealthAura() && bot->duel->Opponent->getClass() != CLASS_DRUID)
            any = inReach = true;  // never seen in this fight: it comes for its opener
        if (!any)
        {
            m.aeN = 0;
            m.stealthMs = 0;
            return false;
        }
        if (!m.stealthMs)
            m.stealthMs = c.now | 1;
        // (an opponent we never saw starts 25 yd out: the first pulses would hit nothing)
        if (!known && c.now - m.stealthMs < 1800)
            inReach = false;
        // hotfix 2026-11-18 (owner): at duel start (opponent never seen yet) no AoE hunt at all; after a Vanish / re-stealth
        // at most core.stealth_aoe_max attempts per episode (Frost Nova counts), none below 30% mana
        bool const aoeFix = Pm(c, PRM_CORE_STEALTH_AOE_FIX) > 0.5f;
        uint32 const aoeMax = aoeFix ? uint32(Pm(c, PRM_CORE_STEALTH_AOE_MAX)) : 6u;
        if (aoeFix && !known)
            inReach = false;
        uint32 const barrier = Rank(c, M_BARRIER);
        if (adjacent && (!aoeFix || (m.aeN < aoeMax && ManaPct(bot) > 30.0f)) && Cast(c, bot, M_NOVA, "frost nova (vanished next to us)"))
        {
            ++m.aeN;
            return true;
        }
        if (barrier && !bot->HasAura(barrier) && Cast(c, bot, M_BARRIER, "ice barrier (enemy in stealth)"))
            return true;
        if (inReach && m.aeN < aoeMax && ManaPct(bot) > 30.0f && c.now - m.aeMs > 1400 && Cast(c, bot, M_AEXPLOSION, "arcane explosion (enemy in stealth)"))
        {
            m.aeMs = c.now;
            ++m.aeN;
            return true;
        }
        return false;
    }

    bool FrostMaintain(Ctx& c, Player* tgt, Player* onMe, float mana)
    {
        Player* bot = c.bot;
        // water elemental first thing in the fight (not with a melee on us, not mid-cast); Cold Snap brings a second one
        // once the first expired (casters11 mirror: our elemental came at 8 s and was gone at 56 s, the old mage's at 3 s
        // and again at 76 s through Cold Snap - half our pet damage)
        bool const vPet = MageFv(c, MF_PET);
        bool petUp = WaterElemental(bot, MageFvRaw(c, MF_PET)) != nullptr;  // (the glyphed pet counts against a druid too)
        // MF_STEALTH: nobody in sight
        if (!c.enemies.empty())
            MageOf(c).aeN = MageOf(c).stealthMs = 0;
        else if (MageFv(c, MF_STEALTH) && MageStealthGuard(c))
            return true;
        // (MF_PET: the summon is an instant - under a melee too)
        if (!petUp && (!onMe || vPet) && tgt && Dist(bot, tgt) < 40.0f && !Casting(bot) && Hp(bot) > 40.0f && Rank(c, M_ELEMENTAL))
        {
            if (Cast(c, bot, M_ELEMENTAL, "summon water elemental"))
            {
                MageOf(c).summonMs = c.now;
                return true;
            }
            uint32 block = Rank(c, M_ICEBLOCK);
            // (not right after a summon: the new pet shows up a tick later - casters16 burned Cold Snap at 0.1 s)
            // (mage.coldsnap_hold: against a team with a melee Cold Snap belongs to the second Ice Block)
            bool holdSnap = false;
            if (block && Pm(c, PRM_MAGE_COLDSNAP_HOLD) > 0.5f)
                for (Player* e : c.enemies)
                    if (IsMeleeP(e))
                        holdSnap = true;
            if (!holdSnap && !onMe && c.now - MageOf(c).summonMs > 10000 && OnCd(bot, Rank(c, M_ELEMENTAL)) && Hp(tgt) > 25.0f && (!block || !OnCd(bot, block) || Hp(bot) > 60.0f) &&
                Cast(c, bot, M_COLDSNAP, "cold snap (elemental)"))
                return true;
        }
        if (MageReflexes(c, tgt, onMe, mana, FLAVOR_FROST))
            return true;
        // MF_CAST: the melee is on us and running wins nothing - hold the position and cast (the layer would kite)
        if (tgt && onMe && !InBreakableCc(tgt) && !DamageImmune(tgt) && MageTurret(c))
        {
            if (MovingNow(bot) && c.s->moving)
                StopMove(c);
            if (!Casting(bot))
                FrostRotation(c, tgt, mana, false);
            return true;
        }
        return false;
    }

    // Fake cast: an interrupt is ready in reach - start the bait (another school) so the kick goes there.
    bool MageBait(Ctx& c, Unit* t, uint32 bait)
    {
        MageMem& m = MageOf(c);
        Player* thr = InterruptThreat(c, 1500);
        if (!thr || !KickAffordable(thr) || MeleeEta(c) < 1.5f)
            return false;
        // a melee kicker: one bait per 5 s; a caster kicker (Counterspell from range): bait on every cast window -
        // the bait is damage too, standing idle until its interrupt is spent is not (v1 frost mirror 7-22)
        if (c.now - m.baitMs < (IsMeleeP(thr) ? 5000u : 1000u))
            return false;
        if (Cast(c, t, bait, "bait cast (fake cast)"))
        {
            m.baitMs = c.now;
            return true;
        }
        return false;
    }

    // A caster with its interrupt ready (Counterspell, Silence) kicks mid-cast from range: start the bait school first so
    // the kick locks the school we do not need (casters11: Fire vs Frost, 3 Fireballs Counterspelled per duel, 0-16).
    // Not a hunter: Silencing Shot is a silence, not a school lockout.
    bool MageRangedBait(Ctx& c, Unit* t, uint32 castMs, uint32 bait)
    {
        // one bait per 6 s: an enemy that holds its interrupt must not keep us on the off-school forever
        if (c.now - MageOf(c).baitMs < 6000)
            return false;
        Player* thr = InterruptThreat(c, castMs + 200);
        return thr && KickAffordable(thr) && !IsMeleeP(thr) && thr->getClass() != CLASS_HUNTER && MageBait(c, t, bait);
    }

    bool FrostRotation(Ctx& c, Unit* t, float mana, bool moving)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t))
            return false;
        // MF_IMMUNE: Cloak of Shadows / Anti-Magic Shell - nothing lands (the layer keeps kiting); Spell Reflection - one
        // Ice Lance takes the charge
        if (MageFv(c, MF_IMMUNE) && MageSpellWall(t))
            return t->HasAura(23920) && !t->HasAura(31224) && !t->HasAura(48707) &&
                   Cast(c, t, M_ICELANCE, "ice lance (into spell reflection)");
        bool frozen = MageFrozen(c, t);
        float th = Hp(t);
        // Brain Freeze: instant Frostfire Bolt (Fireball without it)
        if (bot->HasAura(MA_BRAINFREEZE))
        {
            uint32 ffb = Rank(c, M_FFB) ? M_FFB : M_FIREBALL;
            if (InstantNow(c, ffb) && Cast(c, t, ffb, moving ? "brain freeze (moving)" : "brain freeze"))
                return true;
        }
        // Deep Freeze on a frozen target (Fingers of Frost counts): the frost mage's biggest hit + a stun
        // (mage.team_cc bit 2: kept for the free enemy healer while the damage target is above 40%, the stun would land
        // on that healer and the elemental is there to Freeze it)
        Player* const ccHealer = (uint32(Pm(c, PRM_MAGE_TEAM_CC)) & 2) ? MageCcHealer(c, t) : nullptr;
        bool dfHeld = ccHealer && th >= 40.0f && BtPvp::DrAllows(ccHealer, Rank(c, M_DEEPFREEZE)) &&
                      WaterElemental(bot, true) != nullptr;
        // mage.vs_healer MVH_DFHOLD: the last enemy healer breaks the stun with its trinket at once (owner replay: Deep Freeze
        // at 64%, trinket 0.1 s later) - keep it for a kill window, or for after the trinket
        if (Player* lh = MageLoneHealer(c, MVH_DFHOLD))
            if (lh == t && th >= Pm(c, PRM_MAGE_VSH_DF_HP) && EnemyTrinketUp(lh))
                dfHeld = true;
        if (t->GetTypeId() == TYPEID_PLAYER && MageDfReserve(c, t))  // mage.team bit 2 (TEAM3V3_PURE_BLUE_R1)
            dfHeld = true;
        if (!dfHeld && frozen && BtPvp::DrAllows(t, Rank(c, M_DEEPFREEZE)) && Cast(c, t, M_DEEPFREEZE, "deep freeze (shatter)"))
            return true;
        // Shatter: Ice Lance on a frozen target (moving, or when a Frostbolt cannot finish)
        uint32 fbMs = CastMsOf(c, M_FROSTBOLT);
        bool fbOk = !moving && (MageCastOk(c, fbMs) || MageTurret(c));
        // MF_OPEN (128): a Frostbolt that ends up to 0.6 s after the melee arrives still goes out when no kick can reach us
        // (the 25 yd of a duel start were spent on one Ice Lance: the gate wanted the melee 0.3 s after the cast)
        if (!fbOk && !moving && MageFv(c, MF_OPEN) && !KickThreat(c, fbMs + 200) && MeleeEta(c) > float(fbMs) / 1000.0f - 0.6f)
            fbOk = true;
        if (frozen && (moving || !fbOk || th < 15.0f) && Cast(c, t, M_ICELANCE, moving ? "ice lance shatter (moving)" : "ice lance shatter"))
            return true;
        if (th < 12.0f && Cast(c, t, M_FIREBLAST, "fire blast (execute)"))
            return true;
        // a Frost Ward on the target eats (and may reflect) a Frostbolt: Fire Blast through it (casters11 popped it with
        // Ice Lance: 17 per duel, 2-3 per ward - worse than one Frostbolt into it)
        if (HasWard(t, M_FROSTWARD) && Cast(c, t, M_FIREBLAST, "fire blast (frost ward)"))
            return true;
        // low ourselves: a reflected Frostbolt (Frost Warding) can kill us for real - Fireball through the ward instead
        if (HasWard(t, M_FROSTWARD) && Hp(bot) < 35.0f && !moving && MageCastOk(c, CastMsOf(c, M_FIREBALL)) &&
            Cast(c, t, M_FIREBALL, "fireball (frost ward, low)"))
            return true;
        if (!moving)
        {
            // (v6 tried Fireball into a Frost Ward: 160 slow untalented Fireballs per 35 duels, worse - a ward eats one
            // Frostbolt at most)
            // mage.kick_respect: a Kick ready under a melee we cannot leave - Fireball bait first (after a small human
            // reaction delay), Frostbolts once it went through un-kicked
            bool respectHold = false;
            if (fbOk && KickRespectOn(c) && KickRespectGate(c) && KickThreat(c, fbMs + 200) && !KickRespectFree(c))
            {
                MageMem& rm = MageOf(c);
                uint32 const delay = 350 + uint32((bot->GetGUID().GetCounter() * 7 + c.now / 3000) % 350);
                if (c.now - rm.rgateMs >= delay && c.now - rm.rbaitMs > 2500 && Cast(c, t, M_FIREBALL, "bait cast (kick respect)"))
                {
                    rm.rbaitMs = c.now;
                    return true;
                }
                respectHold = true;  // waiting out the delay / the bait: instants below
            }
            if (fbOk && !respectHold)
            {
                if (MageRangedBait(c, t, fbMs, FLAVOR_FROST.baitSpell))
                    return true;
                if (MageToRange(c, t, M_FROSTBOLT))
                    return true;
                if (Cast(c, t, M_FROSTBOLT, frozen ? "frostbolt (shatter)" : "frostbolt"))
                {
                    if (KickRespectOn(c))
                        MageOf(c).rokMs = c.now;
                    return true;
                }
                // Frost locked out (a kick landed): Fireball until it is back
                if (Ready(c, Rank(c, M_FROSTBOLT)) && Cast(c, t, M_FIREBALL, "fireball (frost locked)"))
                    return true;
            }
            else if (MageBait(c, t, FLAVOR_FROST.baitSpell))
                return true;
        }
        // instants on the move / under an interrupt threat
        Player* tp = t->ToPlayer();
        if (tp && IsMeleeP(tp) && Dist(bot, t) <= 9.0f && !Slowed(t) && Cast(c, t, M_CONE, "cone of cold"))
            return true;
        // mage.mana_eco bit 2: a free enemy healer tops the target up - a plain Fire Blast (4.8% of our mana) or Ice Lance
        // buys nothing there and the mana is gone when a real window comes (2v2 vs Arms + Disc: 9% mana from 40 s on, the
        // enemy priest runs dry at 80-100 s). They stay for a target below 35%, with the healer controlled, or above
        // 80% mana.
        bool ecoHold = false;
        if ((uint32(Pm(c, PRM_MAGE_MANA_ECO)) & 2) && th >= 35.0f && mana < 80.0f)
            for (Player* e : c.enemies)
                if (IsHealerP(e) && e != t && !Controlled(e) && !InBreakableCc(e))
                    ecoHold = true;
        if (!ecoHold && Cast(c, t, M_FIREBLAST, moving ? "fire blast (moving)" : "fire blast"))
            return true;
        // a plain Ice Lance is a third of a Frostbolt: only with mana to spare (v3: OOM kiting a warrior to a timeout)
        if (!ecoHold && mana > 55.0f && Cast(c, t, M_ICELANCE, moving ? "ice lance (moving)" : "ice lance"))
            return true;
        return false;
    }

    // Wand when out of mana (attack mode of the ranged layer: armed only standing, dropped on the run)
    void MageWand(Ctx& c, Unit* t)
    {
        Player* bot = c.bot;
        Spell* cur = bot->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL);
        bool oom = ManaPct(bot) < 12.0f;
        if (!t || !oom || InBreakableCc(t) || SpellImmune(c, t))
        {
            if (cur)
                bot->InterruptSpell(CURRENT_AUTOREPEAT_SPELL);
            return;
        }
        if (cur && cur->m_targets.GetUnitTarget() == t)
            return;
        if (cur)
            bot->InterruptSpell(CURRENT_AUTOREPEAT_SPELL);
        if (!bot->GetWeaponForAttack(RANGED_ATTACK) || Dist(bot, t) > 29.0f || !Los(bot, t) || Casting(bot) ||
            SpellImmune(c, t))
            return;
        if (MovingNow(bot))
            StopMove(c);
        Face(bot, t);
        bot->SetSelection(t->GetGUID());
        if (bot->CastSpell(t, P_WAND, false) == SPELL_CAST_OK)
            Act(c, "wand (oom)");
    }

    RangedSpec const SPEC_MAGE_FROST = {&KIT_MAGE_FROST, &FrostRotation, nullptr, &FrostMaintain, &MageWand, &MageKick};
}  // namespace BrainImpl
