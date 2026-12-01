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
 *
 * ctl.r3 (CONTROL_R3, default 0, works on top of ctl.mode or alone): the healer CC as the finisher of a kill "go".
 *   1  go gate: offensive healer CC only when it converts - kill target below ctl.go_hp, or below ctl.go_burst_hp with
 *      our stun on it / our burst running (or ready, with bit 2); a damage dealer of ours free and in reach; full DR.
 *   2  go commit: the enemy healer in a hard CC (>= 2.5 s): our DPS fires its cooldowns and stuns the kill target, our
 *      healer damages the kill target while every ally is above ctl.go_safe_hp.
 *   4  healer go: our healer CCs the enemy healer in a go, walking up to ctl.go_walk_yd for Psychic Scream / HoJ.
 *   8  DR chain: the next healer CC as the last ends only at full DR (another DR category), while the go is on.
 *   16 class rules: Deep Freeze with Fingers of Frost in the mage table; no fear onto a target with a DoT.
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
        CF_DMG = 8192,     // deals damage (breaks a breakable CC already on the target)
        CF_R3 = 16384      // ctl.r3 bit 16 only (class rules of CONTROL_R3)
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
            {118, CF_OFF | CF_PEEL | CF_NODOT | CF_HEALS, 0.0f},                         // Polymorph
            // Deep Freeze (Frost): 5 s stun, instant, only on a frozen target - Fingers of Frost makes any target count
            // (wowhead.com/wotlk/spell=44572, spell=44544); Controlled-stun DR (AC SpellMgr GetDiminishingReturnsGroupForSpell)
            {44572, CF_OFFKILL | CF_PEEL | CF_R3, 0.0f}};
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
        uint32 goMs = 0;    // ctl.r3 bit 2: our last go-commit action (burst / stun)
    };

    uint32 CtlR3(Ctx& c) { return uint32(Pm(c, PRM_CTL_R3)); }

    // The next application lands at full duration (DR level 1): a half-duration healer CC halves the damage window and
    // the third one is immune - 3.3.5 DR: 100% / 50% / 25% / immune, reset after 15 s (warcraft.wiki.gg "Diminishing
    // returns", WotLK categories; AC Unit::GetDiminishing / SpellMgr GetDiminishingReturnsGroupForSpell). In 3.3.5 Blind
    // shares the Fear DR with Psychic Scream / Fear / Intimidating Shout, Freezing Arrow / Wyvern Sting / Polymorph /
    // Repentance / Gouge / Sap share Disorient-type groups, Scatter Shot and Cyclone have their own.
    bool CtlDrFull(Unit* t, uint32 id)
    {
        SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
        if (!si)
            return false;
        DiminishingGroup g = GetDiminishingReturnsGroupForSpell(si, false);
        return g == DIMINISHING_NONE || t->GetDiminishing(g) == DIMINISHING_LEVEL_1;
    }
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

    // ctl.why_log: the source line of the last CtlTry refusal (bench diagnostics, Gemini / Fable review 2026-11-28)
    thread_local int tlCtlNo = 0;
    int CtlNo(int line)
    {
        tlCtlNo = line;
        return 0;
    }

    // One control spell on t. Returns 1 = cast, 2 = walking into its reach, 0 = not now.
    // kill: our kill target (AoE / breakable rules), walk: allowed to walk into reach.
    // fullDr (ctl.r3 bits 1 / 8): only at full duration; walkYd >= 0: this walk limit instead of ctl.walk_yd.
    int CtlTry(Ctx& c, Player* t, CtlSpell const& cs, Player* kill, bool walk, char const* why, bool fullDr = false,
               float walkYd = -1.0f)
    {
        Player* bot = c.bot;
        uint32 const r3 = CtlR3(c);
        if ((cs.f & CF_R3) && !(r3 & 16u))
            return CtlNo(__LINE__);
        uint32 id = Rank(c, cs.first);
        if (!id || !Ready(c, id))
            return CtlNo(__LINE__);
        SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
        if (!si || DamageImmune(t) || !BtPvp::DrAllows(t, id) || CtlClaimed(c, t))
            return CtlNo(__LINE__);
        if (fullDr && !CtlDrFull(t, id))
            return CtlNo(__LINE__);
        // Deep Freeze needs a frozen target; Fingers of Frost (44544 / 74396) lets it go on any target
        if (cs.first == 44572 && !bot->HasAura(44544) && !bot->HasAura(74396) && !t->HasAuraState(AURA_STATE_FROZEN, nullptr, bot))
            return CtlNo(__LINE__);
        // ctl.r3 bit 16: a fear breaks after a small amount of damage (3.3.5: Fear / Psychic Scream / Intimidating Shout
        // end on damage, warcraft.wiki.gg "Fear (mechanic)"): not onto a target with a DoT ticking (bench3 round 1, warlock
        // Fears on the enemy healer: 0 of 16 converted, the lock had it targeted and dotted 36% of the fear's time)
        if ((r3 & 16u) && (cs.f & CF_FEAR) && BtPvp::HasDamageOverTime(t))
            return CtlNo(__LINE__);
        bool const druidForm = bot->getClass() == CLASS_DRUID && bot->GetShapeshiftForm() != FORM_NONE &&
                               si->CheckShapeshift(bot->GetShapeshiftForm()) != SPELL_CAST_OK;
        ShapeshiftForm const form = bot->GetShapeshiftForm();
        bool const swift = (cs.f & CF_SWIFT) && druidForm && (form == FORM_CAT || form == FORM_BEAR || form == FORM_DIREBEAR);
        if (swift && !bot->HasAura(69369))
            return CtlNo(__LINE__);  // feral: only the instant Predator's Swiftness Cyclone
        uint32 castMs = swift ? 0 : CastMsOf(c, cs.first);
        int32 lead = int32(castMs) + ((cs.f & CF_GROUND) ? 1000 : 250);
        // no overlap: the next link lands as the last one ends (a cast may start into a CC that ends before it lands);
        // nothing that deals damage onto a breakable CC
        if (HardCcLeft(t) > lead || ((cs.f & CF_DMG) && InBreakableCc(t)))
            return CtlNo(__LINE__);
        if ((cs.f & CF_NODOT) && BtPvp::HasDamageOverTime(t))
            return CtlNo(__LINE__);
        if ((cs.f & CF_FEAR) && FearImmune(t))
            return CtlNo(__LINE__);
        if ((cs.f & CF_HEALS) && Hp(t) < 40.0f)
            return CtlNo(__LINE__);
        if (cs.f & CF_SILENCE)
        {
            if (IsMeleeP(t) || t->HasAuraType(SPELL_AURA_MOD_SILENCE) || t->HasAuraType(SPELL_AURA_MOD_PACIFY_SILENCE))
                return CtlNo(__LINE__);
        }
        if ((cs.f & CF_PULL) && Dist(bot, t) < 10.0f)
            return CtlNo(__LINE__);
        // caster-centred AoE (Scream, Howl, Shout, Hungering Cold): not over the kill target (unless it is the target),
        // nor over one of our breakable CCs
        if (cs.aoe > 0.0f)
            for (Player* e : c.enemies)
            {
                if (e == t || Dist(bot, e) > cs.aoe + 1.0f)
                    continue;
                if ((e == kill && t != kill) || InBreakableCc(e))
                    return CtlNo(__LINE__);
            }
        // reach
        float reach = (cs.f & CF_SELFAOE) ? cs.aoe - 1.0f : si->GetMaxRange(false, bot) - 0.5f;
        float d = Dist(bot, t);
        if (d > reach || !Los(bot, t))
        {
            if (walkYd < 0.0f)
                walkYd = Pm(c, PRM_CTL_WALK_YD);
            if (!walk || walkYd <= 0.0f || d - reach > walkYd || Rooted(bot) || (!IsMeleeP(bot) && MeleeOn(c, bot, 6.0f)) ||
                Hp(bot) < 50.0f || (castMs && !(cs.f & CF_SHORT)))
                return CtlNo(__LINE__);
            CtlMem& m = CtlOf(c);
            m.walkMs = c.now;
            std::string w = std::string("ctl: to ") + (si->SpellName[0] ? si->SpellName[0] : "cc") + " reach (" + why + ")";
            MoveTo(c, t->GetPositionX(), t->GetPositionY(), t->GetPositionZ(), w.c_str());
            return 2;
        }
        if (castMs && !CtlKickSafe(c, castMs + 200))
            return CtlNo(__LINE__);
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
            return CtlNo(__LINE__);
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
        std::string whyOut;  // ctl.why_log
        // instants first (a peel is late by nature), then the cast-time CCs (kick-safe); the healer's early hook only
        // the instants
        // ctl.peel_reach_first (bench 2026-11-29: vs Feral / Rogue / Disc the Shadow priest landed 16 Psychic Screams and 0
        // Psychic Horrors on the warlock's attackers in 146 warlock deaths, 17 yd away - "walk to Scream reach" counted as
        // the peel and Horror, 30 yd, was never tried): every peel castable from here first, the walk into a short reach after
        bool const reachFirst = Pm(c, PRM_CTL_PEEL_REACH_FIRST) > 0.5f;
        for (int wpass = 0; wpass < (reachFirst ? 2 : 1); ++wpass)
        for (int pass = 0; pass < 2; ++pass)
            for (CtlSpell const& cs : tab)
            {
                if (!(cs.f & CF_PEEL))
                    continue;
                bool instant = InstantNow(c, cs.first) || ((cs.f & CF_SWIFT) && c.bot->HasAura(69369));
                if ((pass == 0) != instant || (pass == 1 && healerEarly))
                    continue;
                bool const canWalk = walk && (cs.f & CF_SHORT) && (!reachFirst || wpass == 1);
                if (reachFirst && wpass == 1 && !canWalk)
                    continue;  // second sweep: only the walks
                uint32 id = Rank(c, cs.first);
                SpellInfo const* si = id ? sSpellMgr->GetSpellInfo(id) : nullptr;
                if (!si)
                    continue;
                // ctl.peel_long_hp (Fable S8 review 2026-11-29: Horror at a median 17 s and Coil at 19 s with the team
                // above 80%, then on cooldown in 97% of our first-death windows): a CC with a cooldown of 90 s or more is a
                // peel only below the line, or 20 points above it while the attacker bursts
                if (float const longHp = Pm(c, PRM_CTL_PEEL_LONG_HP); longHp > 0.0f &&
                    std::max(si->RecoveryTime, si->CategoryRecoveryTime) >= 90000 &&
                    !(Hp(bestVic) < longHp || (CtlBursting(bestAtt) && Hp(bestVic) < longHp + 20.0f)))
                    continue;
                bool breakable = BtPvp::BreaksOnDamage(si) || (cs.f & CF_IMMUNE);
                if (onKill && breakable && !killOk)
                    continue;
                if ((cs.f & CF_SILENCE) && IsMeleeP(bestAtt))
                    continue;
                if ((cs.f & CF_PULL) && (bestVic == bot || !IsMeleeP(bestAtt)))
                    continue;
                // ctl.horror_disarm (FERAL_REVIEW.md test 2: 27 of 64 Horrors went on the Feral vs Feral / Rogue / Disc, 17 of 25
                // vs MM / Feral / Disc where the other attacker is a hunter that cannot shoot disarmed): the horror + disarm on
                // another attacker of the same victim when the chosen one is a shapeshifted druid
                Player* att = bestAtt;
                if (cs.first == 64044 && Pm(c, PRM_CTL_HORROR_DISARM) > 0.5f && att->getClass() == CLASS_DRUID &&
                    (att->GetShapeshiftForm() == FORM_CAT || att->GetShapeshiftForm() == FORM_BEAR ||
                     att->GetShapeshiftForm() == FORM_DIREBEAR))
                    for (Player* e : c.enemies)
                    {
                        if (e == att || Controlled(e) || InBreakableCc(e) || (IsHealerP(e) && !IsMeleeP(e)))
                            continue;
                        if (e->GetVictim() != bestVic && e->GetTarget() != bestVic->GetGUID())
                            continue;
                        if (IsMeleeP(e) ? Dist(e, bestVic) > 6.0f : (Dist(e, bestVic) > 40.0f || !Los(e, bestVic)))
                            continue;
                        if (e->getClass() == CLASS_DRUID && e->GetShapeshiftForm() != FORM_NONE)
                            continue;
                        att = e;
                        break;
                    }
                tlCtlNo = 0;
                int r = CtlTry(c, att, cs, kill, canWalk, why);
                if (r)
                    return true;
                if (Pm(c, PRM_CTL_WHY_LOG) > 0.5f)
                    whyOut += " " + std::to_string(cs.first) + ":L" + std::to_string(tlCtlNo);
            }
        // ctl.why_log: no peel went out - per spell the CtlTry line that refused it (0 = skipped before CtlTry: pass /
        // kill-target gate / silence / pull), once per 8 s per bot, to the server log
        if (Pm(c, PRM_CTL_WHY_LOG) > 0.5f && bestVic && Hp(bestVic) < 60.0f)
        {
            thread_local std::unordered_map<uint64, uint32> wl;
            uint32& w = wl[bot->GetGUID().GetRawValue()];
            if (!w || c.now - w > 8000)
            {
                w = c.now;
                LOG_INFO("module", "[Brain] peel why {} spec {}:{} vic {} {:.0f}% att {} kill {} killOk {} cc {} gcd {}:{}", bot->GetName(),
                         uint32(bot->getClass()), uint32(c.s->tab), bestVic == bot ? "self" : "mate", Hp(bestVic), bestAtt->GetName(),
                         bestAtt == kill, killOk, Controlled(bot), Casting(bot), whyOut);
            }
        }
        return false;
    }

    // ------------------------------------------------------------------------------------------------
    // ctl.r3 (CONTROL_R3): the "go" - a healer CC that converts into a kill
    // ------------------------------------------------------------------------------------------------
    // Bench3 rounds 1-2 (rogue / mage / feral / lock + Disc vs rogue + Disc, 560 hard CCs on the enemy healer, scratchpad
    // ccconv.pl): a healer CC with the kill target at >= 60% converted (an enemy died within its duration + 3 s) 0 times
    // in ~200; at 35-60% 10-50%, below 35% 50-100%. The kill target loses 15-25% HP during a full 10 s Blind / 5 s Cyclone
    // with our DPS on it, ~0 with it elsewhere. The CC'ing mage kited the enemy rogue for most of its own Polymorph (the
    // damage never came), the lock had the feared healer targeted / dotted. So: the CC is the finisher of a kill go,
    // not its opener; a damage dealer must be free to use it; it must land at full DR.

    // first-rank ids of the offensive cooldowns (Team.h TeamBurstSpell list, single-rank spells)
    uint32 const CTL_BURSTS[] = {51713, 14177, 13750, 51690, 1719, 46924, 12292, 12472, 12042, 11129, 49206, 49016,
                                 19574, 3045, 53434, 47241, 31884, 50334, 2825, 32182};

    bool CtlBurstReady(Player* p)
    {
        for (uint32 id : CTL_BURSTS)
            if (p->HasSpell(id) && !p->HasSpellCooldown(id))
                return true;
        return false;
    }

    // An ally that can deal damage to the kill target right now: alive, not controlled, in reach (melee 8 yd, ranged
    // 36 yd + LOS), and a caster not kiting a melee on it. Healers do not count (their damage is extra).
    Player* CtlGoDealer(Ctx& c, Player* kill)
    {
        Player* best = nullptr;
        for (Player* a : c.allies)
        {
            if (IsHealerP(a) || !a->IsAlive() || Controlled(a) || Hp(a) < 35.0f)
                continue;
            float d = Dist(a, kill);
            if (IsMeleeP(a) ? d > 8.0f : (d > 36.0f || !Los(a, kill)))
                continue;
            if (!IsMeleeP(a))
                if (Player* m = MeleeOn(c, a, 6.0f))
                    if (!InBreakableCc(m) && Hp(a) < 80.0f)
                        continue;  // trained caster: it kites, the window passes without its damage
            if (!best || a == c.bot)
                best = a;
        }
        return best;
    }

    // The go: a healer CC now converts. why = reason for the log, nullptr = no go.
    char const* CtlGoReason(Ctx& c, Player* kill, bool commit)
    {
        if (!kill || DamageImmune(kill) || TeamBigDefensive(c.bot, kill))
            return nullptr;
        Player* dealer = CtlGoDealer(c, kill);
        if (!dealer)
            return nullptr;
        float kh = Hp(kill);
        if (kh < Pm(c, PRM_CTL_GO_HP))
            return "go, kill target low";
        if (kh >= Pm(c, PRM_CTL_GO_BURST_HP))
            return nullptr;
        if (HardCcLeft(kill) >= 1500 && !InBreakableCc(kill) && !kill->HasAura(33786))
            return "go, kill target stunned";
        if (CtlBursting(dealer))
            return "go, burst running";
        if (commit && CtlBurstReady(dealer))
            return "go, burst ready";
        return nullptr;
    }

    // ctl.r3 bit 2 (DPS): the enemy healer / off-target sits in a hard CC with >= 2.5 s left -> the kill target gets our
    // offensive cooldowns and a stun now (retail 3.3.5 arena: "CC the healer, stun the target, burst" - the stun keeps the
    // kill target from its own defensives / running to its healer). One action per tick, the cooldowns first (most are
    // off the GCD).
    bool CtlGoCommit(Ctx& c, Kit const& k)
    {
        Player* bot = c.bot;
        if (IsHealerP(bot) || c.enemies.size() < 2)
            return false;
        Player* kill = TeamKill(c);
        if (!kill || DamageImmune(kill) || TeamBigDefensive(bot, kill) || Hp(kill) >= Pm(c, PRM_CTL_GO_BURST_HP))
            return false;
        Player* off = TeamOff(c, kill);
        if (!off || HardCcLeft(off) < 2500)
            return false;
        float d = Dist(bot, kill);
        if (IsMeleeP(bot) ? !bot->IsWithinMeleeRange(kill) : (d > 36.0f || !Los(bot, kill)))
            return false;
        CtlMem& m = CtlOf(c);
        if (c.now - m.goMs < 400)
            return false;
        for (uint32 b : k.burst)
        {
            if (!b)
                continue;
            uint32 id = Rank(c, b);
            if (!id || bot->HasAura(id) || !Ready(c, id))
                continue;
            if (b == W_BLADESTORM && OurCcNear(c, 10.0f))
                continue;
            SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
            if (!si)
                continue;
            Unit* tgt = si->NeedsExplicitUnitTarget() && !si->IsPositive() ? static_cast<Unit*>(kill) : static_cast<Unit*>(bot);
            if (Cast(c, tgt, b, "ctl: go burst (healer cc'd)"))
            {
                m.goMs = c.now;
                return true;
            }
        }
        if (k.stun && Hp(kill) > 8.0f && !Controlled(kill) && !InBreakableCc(kill) && !PhysImmune(kill))
        {
            uint32 id = Rank(c, k.stun);
            if (id && Ready(c, id) && CtlDrFull(kill, id) && Cast(c, kill, k.stun, "ctl: go stun (healer cc'd)"))
            {
                m.goMs = c.now;
                return true;
            }
        }
        return false;
    }

    // ctl.r3 bit 2 (healer, RoleHealer.h): the kill target our healer damages while the enemy healer sits in a hard CC
    // (>= 2 s left) and every ally is above ctl.go_safe_hp - the heals are not needed for those seconds and the enemy's
    // are not coming (bench3: our Disc wanded or idled through 92% of our CCs on the enemy healer).
    Player* CtlGoTarget(Ctx& c)
    {
        if (!(CtlR3(c) & 2u) || !CtlArena(c) || !IsHealerP(c.bot) || c.enemies.size() < 2)
            return nullptr;
        Player* kill = TeamKill(c);
        if (!kill || DamageImmune(kill) || InBreakableCc(kill) || Hp(kill) >= Pm(c, PRM_CTL_GO_BURST_HP))
            return nullptr;
        Player* off = TeamOff(c, kill);
        if (!off || HardCcLeft(off) < 2000)
            return nullptr;
        for (Player* a : c.allies)
            if (Hp(a) < Pm(c, PRM_CTL_GO_SAFE_HP))
                return nullptr;
        if (Dist(c.bot, kill) > 36.0f || !Los(c.bot, kill))
            return nullptr;
        return kill;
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
        uint32 const r3 = CtlR3(c);
        bool const gate = (r3 & 1u) != 0;          // ctl.r3 bit 1: the go replaces bit 1's window
        bool const healerGo = (r3 & 4u) != 0;      // ctl.r3 bit 4: our healer CCs in a go, walking for short reach
        bool const healer = IsHealerP(bot);
        if (healer)
            for (Player* a : c.allies)
                if (Hp(a) < Pm(c, healerGo ? PRM_CTL_GO_SAFE_HP : PRM_CTL_OFF_SAFE_HP))
                    return false;
        if (!healer && Hp(bot) < 35.0f)
            return false;
        float kh = Hp(kill);
        bool const stunned = HardCcLeft(kill) >= 1000 && !InBreakableCc(kill) && !kill->HasAura(33786);  // not our Cyclone
        bool burst = false;
        for (Player* a : c.allies)
            if (!IsHealerP(a) && CtlBursting(a))
                burst = true;
        char const* goWhy = gate ? CtlGoReason(c, kill, (r3 & 2u) != 0) : nullptr;
        bool const strong = gate ? goWhy != nullptr : (stunned || burst || kh < Pm(c, PRM_CTL_OFF_KILL_HP));
        bool const window = gate ? goWhy != nullptr : ((mode & 1u) && (strong || kh < Pm(c, PRM_CTL_OFF_HP)));
        // chain: the healer is in a CC now (anyone's on our side) that ends within ~2 s, the kill is still on
        // (ctl.r3 bit 8: the go is still on - kill target below ctl.go_burst_hp - and the next link only at full DR)
        int32 left = HardCcLeft(off);
        bool const drChain = (r3 & 8u) != 0;
        bool const chain = ((mode & 8u) || drChain) && left > 0 && left <= 2000 &&
                           kh < (drChain ? Pm(c, PRM_CTL_GO_BURST_HP) : Pm(c, PRM_CTL_CHAIN_HP));
        if (!window && !chain)
            return false;
        char const* why = "off-target, kill window";
        if (chain && !window)
            why = "chain";
        else if (gate)
            why = goWhy;
        else if (IsHealerP(off))
            why = stunned ? "healer, kill target stunned" : burst ? "healer, burst" : "healer, kill window";
        bool const fullDr = (window && gate) || (chain && !window && drChain);
        for (CtlSpell const& cs : tab)
        {
            if (!(cs.f & (CF_OFF | CF_OFFKILL)) || ((cs.f & CF_OFFKILL) && !(cs.f & CF_OFF) && !strong && !(chain && drChain)))
                continue;
            if ((cs.f & CF_PULL) || ((cs.f & CF_SILENCE) && !IsHealerP(off) && IsMeleeP(off)))
                continue;
            // a DPS walks only for its short-reach CCs; a healer only with ctl.r3 bit 4 in a go (Psychic Scream / HoJ:
            // the Disc and the enemy healer stood 20+ yd apart in 111 of 115 kill windows, bench3 mirror)
            bool walk = (cs.f & CF_SHORT) && (!healer || (healerGo && window));
            float walkYd = healer ? Pm(c, PRM_CTL_GO_WALK_YD) : -1.0f;
            int r = CtlTry(c, off, cs, kill, walk, why, fullDr, walkYd);
            if (r)
                return true;
        }
        return false;
    }

    // From TeamTick (every role, after survival / interrupts). true = acted.
    bool CtlTick(Ctx& c, Kit const& k)
    {
        uint32 mode = uint32(Pm(c, PRM_CTL_MODE));
        uint32 r3 = CtlR3(c);
        if ((!mode && !r3) || !CtlArena(c) || Casting(c.bot))
            return false;
        // ctl.r3 bit 2: the commit is not a control cast (no 1 s spacing)
        if ((r3 & 2u) && CtlGoCommit(c, k))
            return true;
        CtlMem& m = CtlOf(c);
        if (c.now - m.ccMs < 1000)
            return false;
        if ((mode & 2u) && CtlPeel(c, false))
            return true;
        if (((mode & 9u) || (r3 & 13u)) && CtlOffense(c, mode))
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
