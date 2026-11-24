/*
 * mod-bot-tactics - PvP brain, arena control layer (ctl.*, included by BrainImpl.h after Team.h).
 *
 * Owner feedback 2026-11-25 (rogue + Disc vs bot teams, 115 saved 2v2 replays): no control play. Hard CC on his healer
 * per match: Cheap Shot / Kidney / Gnaw / Charge stuns 1.2, everything else 0.3 (Polymorph 1 in 14 Frost mage matches,
 * Hex 0 in 24 shaman matches, Cyclone 0 in 15 Resto druid matches, Fear 0 in 20 warlock matches). He sits on an enemy
 * DPS 55% of the time; in the reach of the enemy CC the bot that should peel him did so 0.0-0.2 times per match
 * (Resto druid 19 s per match in reach, 0 CC; Resto shaman 12 s, 0.06; Holy paladin 15 s, 0.08). Every healer CC of
 * the specs waits for the kill target below 45-50% (melee.killwindow_hp, the specs' own "kill window"), a hp the bot
 * teams never reach against him; team.kill_window / Brain.Team are off on live. CONTROL_R1.md has the numbers.
 *
 * One planner for every class, from a per-class table (rank-1 ids; the kit decides nothing here):
 *   offense (bit 1)  the enemy healer (else the off-target) is CC'd when a kill is on: the kill target is below
 *                    ctl.off_hp, or it sits in a teammate's stun, or a teammate has an offensive cooldown running.
 *                    Short CCs (Death Coil, HoJ, Scatter Shot, Psychic Horror, Silence, Gouge, Strangulate, Concussion
 *                    Blow) only in the strong window (stun / burst / kill target below ctl.off_kill_hp).
 *   chain   (bit 8)  the next CC on the enemy healer lands as the current one ends (DR allowing), kill below ctl.chain_hp.
 *   peel    (bit 2)  a teammate (our healer below ctl.peel_heal_hp, a DPS below ctl.peel_hp, two enemies on it, or an
 *                    enemy burst cooldown on it) gets its attacker CC'd; a breakable CC on our own kill target only
 *                    below ctl.peel_kill_hp (the damage would break it at once - then our team swaps).
 *   step in (bit 4)  healers walk up to ctl.walk_yd for an instant peel (Psychic Scream, Hammer of Justice, Howl ...).
 * Rules for every CC: DR at full / half duration (BtPvp::DrAllows), no overlap (the target's hard CC must end within the
 * cast time + 0.25 s - the next link lands as the last ends), not onto a teammate's CC in flight (Team.h claims), no
 * breakable CC on a target with a DoT, no caster-centred AoE that also catches the kill target or one of our breakable
 * CCs, no fear into Berserker Rage / Fear Ward / Lichborne / Bladestorm. A cast-time CC is started only when no
 * interrupt can reach it the way a player reads it: kickers that are controlled, busy casting, out of reach, or seen
 * using their interrupt (cooldown running) do not count (Felhunter Spell Lock included).
 * Retail 3.3.5 (arena, Wrath S5-S8): the healer CC is the kill setup (stun the target, CC the healer, burst), and the
 * DPS / healer peel the partner's attacker (Psychic Scream, Fear, Death Coil, Hex, Cyclone, HoJ) - see CONTROL_R1.md.
 *
 * Every action goes to lastExecAction as "ctl: ..." for the recorder.
 */

#ifndef MOD_BOT_TACTICS_BRAIN_CONTROL_H
#define MOD_BOT_TACTICS_BRAIN_CONTROL_H

namespace BrainImpl
{
    enum CtlFlag : uint16
    {
        CF_OFF = 1,        // offensive CC (enemy healer / off-target) in any window
        CF_OFFKILL = 2,    // offensive CC only in the strong window (stun / burst / kill target low)
        CF_PEEL = 4,       // peel CC on a teammate's attacker
        CF_NODOT = 8,      // breaks on any damage: not onto a DoT
        CF_SELFAOE = 16,   // caster-centred AoE (aoe = radius): the target must stand in it
        CF_GROUND = 32,    // ground-targeted at the unit (Freezing Arrow)
        CF_SWIFT = 64,     // druid: in Cat / Bear Form only as an instant Predator's Swiftness cast
        CF_PULL = 128,     // Death Grip: pulls the attacker to us (peel), not from close by
        CF_SILENCE = 256,  // a silence: healers / casters only, not onto a silenced one
        CF_IMMUNE = 512,   // the target becomes immune (Cyclone): like a breakable CC on our kill target
        CF_FEAR = 1024,    // a fear: not into a fear immunity
        CF_SHORT = 2048,   // short reach (<= 10 yd): melee and step-in walks
        CF_HEALS = 4096,   // Polymorph heals its target: not onto one below 40%
        CF_DMG = 8192      // deals damage (breaks a breakable CC already on the target)
    };

    struct CtlSpell
    {
        uint32 first;
        uint16 f;
        float aoe;  // caster-centred radius that also catches others (0 = single target)
    };

    // Per-class control table, preference order for the offense (rank-1 ids; a spell the bot does not know is skipped).
    std::vector<CtlSpell> const& CtlTable(uint8 cls)
    {
        static std::vector<CtlSpell> const none;
        static std::vector<CtlSpell> const mage = {
            {118, CF_OFF | CF_PEEL | CF_NODOT | CF_HEALS, 0.0f}};                        // Polymorph
        static std::vector<CtlSpell> const lock = {
            {5782, CF_OFF | CF_PEEL | CF_FEAR, 0.0f},                                     // Fear
            {5484, CF_OFF | CF_PEEL | CF_FEAR | CF_SELFAOE | CF_SHORT, 10.0f},           // Howl of Terror
            {6789, CF_OFFKILL | CF_PEEL | CF_DMG, 0.0f}};                                    // Death Coil
        static std::vector<CtlSpell> const priest = {
            {8122, CF_OFF | CF_PEEL | CF_FEAR | CF_SELFAOE | CF_SHORT, 8.0f},            // Psychic Scream
            {64044, CF_OFFKILL | CF_PEEL, 0.0f},                                          // Psychic Horror (Shadow)
            {15487, CF_OFFKILL | CF_SILENCE, 0.0f}};                                      // Silence (Shadow)
        static std::vector<CtlSpell> const rogue = {
            {2094, CF_OFF | CF_PEEL | CF_NODOT, 0.0f},                                    // Blind
            {1776, CF_OFFKILL | CF_PEEL | CF_NODOT | CF_SHORT | CF_DMG, 0.0f}};            // Gouge
        static std::vector<CtlSpell> const druid = {
            {33786, CF_OFF | CF_PEEL | CF_SWIFT | CF_IMMUNE, 0.0f}};                      // Cyclone
        static std::vector<CtlSpell> const shaman = {
            {51514, CF_OFF | CF_PEEL | CF_NODOT, 0.0f}};                                  // Hex
        static std::vector<CtlSpell> const hunter = {
            {19386, CF_OFF | CF_PEEL | CF_NODOT, 0.0f},                                   // Wyvern Sting (Survival)
            {60192, CF_OFF | CF_PEEL | CF_NODOT | CF_GROUND, 0.0f},                       // Freezing Arrow
            {19503, CF_OFFKILL | CF_PEEL | CF_NODOT | CF_SHORT | CF_DMG, 0.0f}};            // Scatter Shot
        static std::vector<CtlSpell> const pal = {
            {20066, CF_OFF | CF_PEEL | CF_NODOT, 0.0f},                                   // Repentance (Ret)
            {853, CF_OFFKILL | CF_PEEL | CF_SHORT, 0.0f}};                                // Hammer of Justice
        static std::vector<CtlSpell> const warrior = {
            {5246, CF_OFF | CF_PEEL | CF_FEAR | CF_SHORT, 10.0f},                         // Intimidating Shout
            {12809, CF_OFFKILL | CF_PEEL | CF_SHORT | CF_DMG, 0.0f}};            // Concussion Blow (Prot)
        static std::vector<CtlSpell> const dk = {
            {47476, CF_OFFKILL | CF_PEEL | CF_SILENCE, 0.0f},                             // Strangulate
            {49203, CF_PEEL | CF_NODOT | CF_SELFAOE | CF_SHORT, 10.0f},                  // Hungering Cold (Frost)
            {49576, CF_PEEL | CF_PULL, 0.0f}};                                            // Death Grip
        switch (cls)
        {
            case CLASS_MAGE: return mage;
            case CLASS_WARLOCK: return lock;
            case CLASS_PRIEST: return priest;
            case CLASS_ROGUE: return rogue;
            case CLASS_DRUID: return druid;
            case CLASS_SHAMAN: return shaman;
            case CLASS_HUNTER: return hunter;
            case CLASS_PALADIN: return pal;
            case CLASS_WARRIOR: return warrior;
            case CLASS_DEATH_KNIGHT: return dk;
            default: return none;
        }
    }

    struct CtlMem
    {
        uint32 ccMs = 0;    // our last control cast
        uint32 walkMs = 0;  // our last walk into reach
    };
    std::mutex g_ctlLock;
    std::unordered_map<uint64, CtlMem> g_ctl;

    CtlMem& CtlOf(Ctx& c)
    {
        std::lock_guard<std::mutex> lock(g_ctlLock);
        return g_ctl[c.bot->GetGUID().GetRawValue()];
    }

    bool CtlArena(Ctx& c)
    {
        // (Holy priest: not part of this layer - its brain is worked on separately)
        if (c.bot->getClass() == CLASS_PRIEST && c.s->tab == 1)
            return false;
        return !c.world && c.bg && c.bg->isArena() && !c.bot->duel && c.allies.size() > 1;
    }

    // an offensive cooldown of u's own running on it (Team.h burst list: Recklessness, Bladestorm, Berserk, Icy Veins ...)
    bool CtlBursting(Unit* u)
    {
        for (auto const& kv : u->GetAppliedAuras())
            if (kv.second->IsPositive() && kv.second->GetBase()->GetCasterGUID() == u->GetGUID() && TeamBurstSpell(kv.first))
                return true;
        return false;
    }

    // A cast of castMs can finish, read the way a player reads it: an enemy with an interrupt in reach counts unless it
    // is controlled, busy with a cast of its own, or was seen using it (its cooldown runs). Felhunter Spell Lock too.
    bool CtlKickSafe(Ctx& c, uint32 castMs)
    {
        if (!castMs)
            return true;
        Player* bot = c.bot;
        for (Player* e : c.enemies)
        {
            if (HardCcLeft(e) >= int32(castMs) || InBreakableCc(e))
                continue;
            if (Pet* p = e->GetPet())
                if (p->IsAlive() && p->GetEntry() == 417 && p->GetDistance(bot) < 31.0f && p->IsWithinLOSInMap(bot))
                    for (uint32 sl : {19244u, 19647u})
                        if (p->HasSpell(sl) && !p->HasSpellCooldown(sl))
                            return false;
            if (Spell* sp = e->GetCurrentSpell(CURRENT_GENERIC_SPELL))
                if (sp->getState() != SPELL_STATE_DELAYED && sp->GetCastTimeRemaining() > 600)
                    continue;  // busy: its own cast first
            if (e->GetCurrentSpell(CURRENT_CHANNELED_SPELL) || !KickAffordable(e))
                continue;
            for (uint32 id : INTERRUPTS)
            {
                if (!e->HasSpell(id) || e->GetSpellCooldownDelay(id) > castMs / 2)
                    continue;
                SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
                float r = si ? std::max(si->GetMaxRange(false), 5.0f) : 5.0f;
                float closing = 0.0f;
                if (!Rooted(e) && r <= 6.0f)
                    closing = (Slowed(e) ? 2.5f : 6.0f) * float(castMs) / 1000.0f;
                float d = Dist(e, bot);
                if (d > r + 1.5f + closing || (d > 6.0f && !Los(e, bot)))
                    continue;
                return false;
            }
        }
        // a rogue that just went into stealth next to us
        for (Ctx::Ghost const& g : c.hidden)
            if (g.age < 4000 && g.p->getClass() == CLASS_ROGUE && bot->GetDistance(g.x, g.y, g.z) < 15.0f)
                return false;
        return true;
    }

    bool CtlClaimed(Ctx& c, Unit* t)
    {
        TeamPlan& pl = PlanOf(c);
        auto it = pl.claims.find(t->GetGUID().GetRawValue());
        return it != pl.claims.end() && it->second.by != c.bot->GetGUID().GetRawValue() && c.now < it->second.until;
    }

    // One control spell on t. Returns 1 = cast, 2 = walking into its reach, 0 = not now.
    // kill: our kill target (AoE / breakable rules), walk: allowed to walk into reach.
    int CtlTry(Ctx& c, Player* t, CtlSpell const& cs, Player* kill, bool walk, char const* why)
    {
        Player* bot = c.bot;
        uint32 id = Rank(c, cs.first);
        if (!id || !Ready(c, id))
            return 0;
        SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
        if (!si || DamageImmune(t) || !BtPvp::DrAllows(t, id) || CtlClaimed(c, t))
            return 0;
        bool const druidForm = bot->getClass() == CLASS_DRUID && bot->GetShapeshiftForm() != FORM_NONE &&
                               si->CheckShapeshift(bot->GetShapeshiftForm()) != SPELL_CAST_OK;
        ShapeshiftForm const form = bot->GetShapeshiftForm();
        bool const swift = (cs.f & CF_SWIFT) && druidForm && (form == FORM_CAT || form == FORM_BEAR || form == FORM_DIREBEAR);
        if (swift && !bot->HasAura(69369))
            return 0;  // feral: only the instant Predator's Swiftness Cyclone
        uint32 castMs = swift ? 0 : CastMsOf(c, cs.first);
        int32 lead = int32(castMs) + ((cs.f & CF_GROUND) ? 1000 : 250);
        // no overlap: the next link lands as the last one ends (a cast may start into a CC that ends before it lands);
        // nothing that deals damage onto a breakable CC
        if (HardCcLeft(t) > lead || ((cs.f & CF_DMG) && InBreakableCc(t)))
            return 0;
        if ((cs.f & CF_NODOT) && BtPvp::HasDamageOverTime(t))
            return 0;
        if ((cs.f & CF_FEAR) && FearImmune(t))
            return 0;
        if ((cs.f & CF_HEALS) && Hp(t) < 40.0f)
            return 0;
        if (cs.f & CF_SILENCE)
        {
            if (IsMeleeP(t) || t->HasAuraType(SPELL_AURA_MOD_SILENCE) || t->HasAuraType(SPELL_AURA_MOD_PACIFY_SILENCE))
                return 0;
        }
        if ((cs.f & CF_PULL) && Dist(bot, t) < 10.0f)
            return 0;
        // caster-centred AoE (Scream, Howl, Shout, Hungering Cold): not over the kill target (unless it is the target),
        // nor over one of our breakable CCs
        if (cs.aoe > 0.0f)
            for (Player* e : c.enemies)
            {
                if (e == t || Dist(bot, e) > cs.aoe + 1.0f)
                    continue;
                if ((e == kill && t != kill) || InBreakableCc(e))
                    return 0;
            }
        // reach
        float reach = (cs.f & CF_SELFAOE) ? cs.aoe - 1.0f : si->GetMaxRange(false, bot) - 0.5f;
        float d = Dist(bot, t);
        if (d > reach || !Los(bot, t))
        {
            float walkYd = Pm(c, PRM_CTL_WALK_YD);
            if (!walk || walkYd <= 0.0f || d - reach > walkYd || Rooted(bot) || (!IsMeleeP(bot) && MeleeOn(c, bot, 6.0f)) ||
                Hp(bot) < 50.0f || (castMs && !(cs.f & CF_SHORT)))
                return 0;
            CtlMem& m = CtlOf(c);
            m.walkMs = c.now;
            std::string w = std::string("ctl: to ") + (si->SpellName[0] ? si->SpellName[0] : "cc") + " reach (" + why + ")";
            MoveTo(c, t->GetPositionX(), t->GetPositionY(), t->GetPositionZ(), w.c_str());
            return 2;
        }
        if (castMs && !CtlKickSafe(c, castMs + 200))
            return 0;
        std::string what = std::string("ctl: ") + (si->SpellName[0] ? si->SpellName[0] : "cc") + " (" + why + ")";
        bool ok = false;
        if (swift)
            ok = SwiftCast(c, t, cs.first, what.c_str());
        else
        {
            if (druidForm)
                bot->RemoveAurasByType(SPELL_AURA_MOD_SHAPESHIFT);  // Tree of Life / Moonkin: the cast needs caster form
            if (cs.f & CF_GROUND)
                ok = CastAt(c, t, cs.first, what.c_str());
            else if (cs.f & CF_SELFAOE)
                ok = Cast(c, bot, cs.first, what.c_str());
            else
                ok = Cast(c, t, cs.first, what.c_str());
        }
        if (!ok)
            return 0;
        CtlMem& m = CtlOf(c);
        m.ccMs = c.now;
        TeamPlan& pl = PlanOf(c);
        pl.claims[t->GetGUID().GetRawValue()] = TeamPlan::Claim{bot->GetGUID().GetRawValue(), c.now + castMs + 600};
        if (BtPvp::BreaksOnDamage(si) || (cs.f & CF_IMMUNE))
        {
            c.co->ccPending = t->GetGUID();  // DamageTarget: nobody hits it for 1.5 s
            c.co->ccPendingMs = c.now;
        }
        return 1;
    }

    // ------------------------------------------------------------------------------------------------
    // peel (bit 2): the attacker of a pressed teammate
    // ------------------------------------------------------------------------------------------------
    bool CtlPeel(Ctx& c, bool healerEarly)
    {
        Player* bot = c.bot;
        bool const healer = IsHealerP(bot);
        std::vector<CtlSpell> const& tab = CtlTable(bot->getClass());
        if (tab.empty())
            return false;
        Player* kill = TeamKill(c);
        Player* bestAtt = nullptr;
        Player* bestVic = nullptr;
        float bestDanger = 0.0f;
        for (Player* a : c.allies)
        {
            if (a == bot && healer)
                continue;  // a healer's self-peel is its spec's
            if (DamageImmune(a))
                continue;
            float hp = Hp(a);
            int n = 0;
            bool burst = false;
            Player* att = nullptr;
            for (Player* e : c.enemies)
            {
                if (Controlled(e) || InBreakableCc(e) || (IsHealerP(e) && !IsMeleeP(e)))
                    continue;
                bool on = e->GetVictim() == a || e->GetTarget() == a->GetGUID();
                if (!on)
                    continue;
                bool reach = IsMeleeP(e) ? Dist(e, a) <= 6.0f : Dist(e, a) <= 40.0f && Los(e, a);
                if (!reach)
                    continue;
                ++n;
                bool b = CtlBursting(e);
                burst = burst || b;
                // the melee first, a bursting one first, then the one closest to us
                if (!att || (b && !CtlBursting(att)) || (IsMeleeP(e) && !IsMeleeP(att)) || Dist(bot, e) < Dist(bot, att))
                    att = e;
            }
            if (!att)
                continue;
            bool isHealer = IsHealerP(a);
            float line = isHealer ? Pm(c, PRM_CTL_PEEL_HEAL_HP) : Pm(c, PRM_CTL_PEEL_HP);
            bool pressed = hp < line || (n >= 2 && hp < 90.0f) || (burst && hp < 85.0f);
            if (!pressed)
                continue;
            // a healer stops healing for an instant peel only while the ally can take one more GCD
            if (healerEarly && hp < 30.0f)
                continue;
            float danger = (100.0f - hp) + 15.0f * float(n - 1) + (burst ? 15.0f : 0.0f) + (isHealer ? 10.0f : 0.0f);
            if (danger > bestDanger)
            {
                bestDanger = danger;
                bestAtt = att;
                bestVic = a;
            }
        }
        if (!bestAtt)
            return false;
        // the attacker is our kill target and about to die: hit it instead
        if (bestAtt == kill && Hp(kill) < 25.0f && Hp(bestVic) > 30.0f)
            return false;
        bool const onKill = bestAtt == kill;
        // A breakable CC on our kill target is normally a last resort (ctl.peel_kill_hp). It is the peel itself when the
        // victim is our healer below ctl.peel_heal_hp (warrior Shout, Blind, Repentance on the melee training it), and when
        // we are the healer peeling a partner below ctl.peel_hp (Disc Psychic Scream). In a 2v2 the attacker is nearly
        // always our kill target: bench3 2026-11-25, 0 Disc and 0 warrior ctl peels in 272 matches.
        bool const healerVic = bestVic != bot && IsHealerP(bestVic) && Hp(bestVic) < Pm(c, PRM_CTL_PEEL_HEAL_HP);
        bool const healerPeels = healer && Hp(bestVic) < Pm(c, PRM_CTL_PEEL_HP);
        bool const killOk = !onKill || Hp(bestVic) < Pm(c, PRM_CTL_PEEL_KILL_HP) || healerVic || healerPeels;
        bool const walk = !healer || (uint32(Pm(c, PRM_CTL_MODE)) & 4u);
        char const* why = bestVic == bot ? "peel self" : (IsHealerP(bestVic) ? "peel healer" : "peel");
        // instants first (a peel is late by nature), then the cast-time CCs (kick-safe); the healer's early hook only
        // the instants
        for (int pass = 0; pass < 2; ++pass)
            for (CtlSpell const& cs : tab)
            {
                if (!(cs.f & CF_PEEL))
                    continue;
                bool instant = InstantNow(c, cs.first) || ((cs.f & CF_SWIFT) && c.bot->HasAura(69369));
                if ((pass == 0) != instant || (pass == 1 && healerEarly))
                    continue;
                uint32 id = Rank(c, cs.first);
                SpellInfo const* si = id ? sSpellMgr->GetSpellInfo(id) : nullptr;
                if (!si)
                    continue;
                bool breakable = BtPvp::BreaksOnDamage(si) || (cs.f & CF_IMMUNE);
                if (onKill && breakable && !killOk)
                    continue;
                if ((cs.f & CF_SILENCE) && IsMeleeP(bestAtt))
                    continue;
                if ((cs.f & CF_PULL) && (bestVic == bot || !IsMeleeP(bestAtt)))
                    continue;
                int r = CtlTry(c, bestAtt, cs, kill, walk && (cs.f & CF_SHORT), why);
                if (r)
                    return true;
            }
        return false;
    }

    // ------------------------------------------------------------------------------------------------
    // offense (bit 1) and chain (bit 8): the enemy healer / the off-target
    // ------------------------------------------------------------------------------------------------
    bool CtlOffense(Ctx& c, uint32 mode)
    {
        Player* bot = c.bot;
        if (c.enemies.size() < 2)
            return false;
        std::vector<CtlSpell> const& tab = CtlTable(bot->getClass());
        if (tab.empty())
            return false;
        Player* kill = TeamKill(c);
        if (!kill || DamageImmune(kill) || TeamBigDefensive(bot, kill))
            return false;
        Player* off = TeamOff(c, kill);
        if (!off || DamageImmune(off) || off == c.order)
            return false;
        bool const healer = IsHealerP(bot);
        if (healer)
            for (Player* a : c.allies)
                if (Hp(a) < Pm(c, PRM_CTL_OFF_SAFE_HP))
                    return false;
        if (!healer && Hp(bot) < 35.0f)
            return false;
        float kh = Hp(kill);
        bool const stunned = HardCcLeft(kill) >= 1000 && !InBreakableCc(kill) && !kill->HasAura(33786);  // not our Cyclone
        bool burst = false;
        for (Player* a : c.allies)
            if (!IsHealerP(a) && CtlBursting(a))
                burst = true;
        bool const strong = stunned || burst || kh < Pm(c, PRM_CTL_OFF_KILL_HP);
        bool const window = (mode & 1u) && (strong || kh < Pm(c, PRM_CTL_OFF_HP));
        // chain: the healer is in a CC now (anyone's on our side) that ends within ~2 s, the kill is still on
        int32 left = HardCcLeft(off);
        bool const chain = (mode & 8u) && left > 0 && left <= 2000 && kh < Pm(c, PRM_CTL_CHAIN_HP);
        if (!window && !chain)
            return false;
        char const* why = "off-target, kill window";
        if (chain && !window)
            why = "chain";
        else if (IsHealerP(off))
            why = stunned ? "healer, kill target stunned" : burst ? "healer, burst" : "healer, kill window";
        for (CtlSpell const& cs : tab)
        {
            if (!(cs.f & (CF_OFF | CF_OFFKILL)) || ((cs.f & CF_OFFKILL) && !(cs.f & CF_OFF) && !strong))
                continue;
            if ((cs.f & CF_PULL) || ((cs.f & CF_SILENCE) && !IsHealerP(off) && IsMeleeP(off)))
                continue;
            // a healer walks for no offense; a DPS only for its short-reach CCs
            int r = CtlTry(c, off, cs, kill, !healer && (cs.f & CF_SHORT), why);
            if (r)
                return true;
        }
        return false;
    }

    // From TeamTick (every role, after survival / interrupts). true = acted.
    bool CtlTick(Ctx& c, Kit const& k)
    {
        (void)k;
        uint32 mode = uint32(Pm(c, PRM_CTL_MODE));
        if (!mode || !CtlArena(c) || Casting(c.bot))
            return false;
        CtlMem& m = CtlOf(c);
        if (c.now - m.ccMs < 1000)
            return false;
        if ((mode & 2u) && CtlPeel(c, false))
            return true;
        if ((mode & 9u) && CtlOffense(c, mode))
            return true;
        return false;
    }

    // RoleHealer.h, before the heals: an instant peel for a pressed teammate (Psychic Scream, HoJ, Hex ...). true = acted.
    bool CtlHealerPeel(Ctx& c)
    {
        uint32 mode = uint32(Pm(c, PRM_CTL_MODE));
        if (!(mode & 2u) || !CtlArena(c) || Casting(c.bot))
            return false;
        CtlMem& m = CtlOf(c);
        if (c.now - m.ccMs < 1000)
            return false;
        return CtlPeel(c, true);
    }
}  // namespace BrainImpl

#endif
