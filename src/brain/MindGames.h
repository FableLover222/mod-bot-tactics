/*
 * mod-bot-tactics - PvP brain: MIND GAMES around casts and interrupts (E:\WoW\build\MINDGAMES_R1.md).
 *
 * Owner request 2026-11-25: bots were predictable - a caster never started a cast into a ready kick (or always cast for
 * real with healer.kick_trade), an attacker kicked every heal / CC the first tick it saw it. A human rolls:
 *
 *   caster side   (mg.mode bit 1 healers through CastSafe, bit 2 DPS casters through KickThreat): an enemy interrupt is
 *                 ready and in reach of a cast - roll per cast decision between
 *                   REAL  cast through it (the kick lands or not),
 *                   FAKE  start the cast and stop it mg.fake_min_ms .. mg.fake_max_ms in while the kicker can still reach
 *                         us (it "looks about to"); when its kick went out elsewhere / it left our reach by then, the
 *                         cast goes through - a fake turns real once the kick is spent,
 *                   HOLD  the old rule (no cast into the kick).
 *                 Below mg.urgent_hp on the lowest ally a healer never holds. A cast already running when a kicker
 *                 comes into reach gets the same roll (real = keep it, fake = stop it soon, hold = stop now).
 *                 The other-school bait casts that already exist are kept as they are and not duplicated here: Disc
 *                 Mind Blast (disc.bait_hp, SPEC_PRIEST_DISC baitSchoolMask Shadow), Resto shaman Lava Burst
 *                 (shaman.resto4 bit 256), Resto druid Nourish (druid.resto bit 8), Shadow priest Holy fake
 *                 (shadow.fable bit 16), mage Fireball (mage.kick_respect / MageBait), warlock Shadow Bolt / Immolate
 *                 (warlock.r1 bit 1, LockBait).
 *   attacker side (bit 4, every kick that goes through InterruptReflex / MeleeInterrupt / CasterKick / Felhunter Spell
 *                 Lock: Kick, Pummel, Shield Bash, Mind Freeze, Strangulate, Counterspell, Wind Shear, Silence,
 *                 Silencing Shot, Spell Lock): one roll per enemy cast, weighted by how much the cast matters
 *                   EARLY after a human reaction (mg.react_min_ms .. mg.react_max_ms from the cast start),
 *                   LATE  when mg.late_min_ms .. mg.late_max_ms of the cast are left (a fake is stopped before that),
 *                   SAVE  pass; kicked after all once the cast starts to matter (importance >= 2),
 *                   SKIP  pass; kicked after all only for importance 3.
 *                 Importance: 3 = a heal on a target below mg.big_hp, or a CC cast at our healer (always kicked);
 *                 2 = a heal below mg.filler_hp, or a CC at anyone else; 1 = a long damage cast of a non-healer;
 *                 0 = a filler (a top-up heal, a healer's damage cast). Pass weight = mg.save_w + mg.skip_w at 0, half of
 *                 that at 1, a sixth at 2, none at 3.
 *   fake awareness (bit 8): every enemy cast of >= 1 s that ended with more than 250 ms left while the enemy was not
 *                 controlled / silenced and no kick of ours had just gone out is counted as a fake of that enemy; each
 *                 (up to 5) adds mg.fake_late to the LATE weight of our next rolls on its casts (cap 90%).
 *   bit 16        fast kicker read (MINDGAMES_R1.md section 2, bench mg1): an enemy that kicked mg.fast_n of our
 *                 casts before mg.fake_min_ms of them had passed reacts faster than any fake stops - against it the
 *                 REAL / FAKE weights keep only mg.fast_keep % (the rest goes to HOLD). The old AI kicks ~100 ms after the
 *                 cast start: a 300-700 ms fake was simply kicked (mage 4.25 kicks taken per match on vs 0.5 off).
 *   bit 32        human kicker (MINDGAMES_R1.md section 3): bots only kicked a cast that was still running and, with the old
 *                 AI, ~100 ms into it, so no fake could ever bait one. With bit 32 an EARLY kick waits mg.hreact_min_ms ..
 *                 mg.hreact_max_ms (250-550) from the cast start instead of mg.react_*, and a kick that was already "on its
 *                 way" goes out anyway: the watched cast stopped on its own (a fake) and our EARLY kick was due within
 *                 mg.commit_min_ms .. mg.commit_max_ms (150-250, rolled per cast) of the stop - the kick is spent on a
 *                 caster that no longer casts (cooldown, no lockout), as a human's would. LATE kicks never commit (late
 *                 beats fakes). Without bit 4 every kick is EARLY with the human reaction (no save / skip / late roll).
 *                 Pet Spell Lock and Strangulate (2 min) never commit.
 *   bit 128       log every roll and a per-fight summary to Server.log ("[MG] ...") - bench only.
 *
 * 3.3.5 retail numbers behind the timing (wowhead.com/wotlk/spell=<id>, warcraft.wiki.gg "Interrupt"):
 *   Kick 1766: 10 s cooldown, 5 s school lockout. Pummel 6552 / Shield Bash 72: 10 s / 12 s cooldown, 4 s / 6 s
 *   lockout. Mind Freeze 47528: 10 s, 4 s. Counterspell 2139: 24 s, 8 s (Improved Counterspell adds a 4 s silence).
 *   Wind Shear 57994: 6 s, 2 s. Spell Lock 19647: 24 s, 6 s (+3 s silence). Silencing Shot 34490: 20 s, 3 s silence.
 *   Strangulate 47476: 120 s (100 s talented), 5 s silence. Arcane Torrent 28730: 120 s, 2 s silence (not used as an
 *   interrupt by the brain). So a baited 10 s kick buys ~6 s of free casting after its 4-5 s lockout.
 *   A cast stopped by its caster costs no GCD: Spell::cancel() calls CancelGlobalCooldown() for a cast still in
 *   SPELL_STATE_PREPARING (AzerothCore Spell.cpp, same as retail 3.3.5 where a cancelled cast refunds the GCD). There is
 *   no server-side spell queue in 3.3.5 (the "Custom Lag Tolerance" queue window came with patch 4.0.1), so the real cast
 *   after a fake goes out on the next brain tick (100 ms).
 *
 * All behaviour is behind mg.mode (default 0): with 0 every function below is a no-op and the callers keep the old
 * rules exactly.
 */

#include "Random.h"

namespace BrainImpl
{
    enum : uint32 { MG_HEAL = 1, MG_DPS = 2, MG_KICK = 4, MG_FAKEAWARE = 8, MG_KICKREAD = 16, MG_COMMIT = 32, MG_LOG = 128 };
    enum : uint8 { MGR_NONE = 0, MGR_REAL = 1, MGR_FAKE = 2, MGR_HOLD = 3 };
    enum : uint8 { MGK_NONE = 0, MGK_EARLY = 1, MGK_LATE = 2, MGK_SAVE = 3, MGK_SKIP = 4 };

    struct MgEnemy
    {
        uint32 spell = 0;     // the enemy cast we watch (0 = none)
        uint32 startMs = 0;   // ... its start (estimated from cast time - remaining)
        uint32 seenMs = 0;    // ... last tick we saw it
        int32 left = 0;       // ... remaining then
        uint8 fakes = 0;      // casts of this enemy that ended early on their own (fake casts / jukes)
        uint8 fastKicks = 0;  // bit 16: our casts this enemy kicked before a fake could have stopped them
        uint32 kickSeenMs = 0; // bit 16: when its last interrupt at us went out (counted once)
        uint8 dec = MGK_NONE; // our kick decision for the watched cast
        uint32 kickAtMs = 0;  // EARLY: not before
        int32 lateLeft = 0;   // LATE: when this much of the cast is left
        uint32 commitMs = 0;  // bit 32: an EARLY kick due this soon after the cast stopped still goes out
    };

    struct MgState
    {
        uint64 coachKey = 0;
        uint32 inst = 0;
        uint32 lastMs = 0;
        // caster side
        uint8 roll = MGR_NONE;
        bool rollHealer = false;
        uint32 rollUntil = 0;
        uint32 jukeMs = 0;     // mg.urgent_juke: last forced fake in urgent mode
        uint32 bSpell = 0;     // our cast bound to a REAL / FAKE roll
        uint32 bStart = 0;
        uint32 bCancelAt = 0;
        bool bFake = false;
        bool bHealer = false;
        uint32 oSpell = 0;     // bit 16: our last cast of >= 1 s (any, rolled or not), its start and last tick seen
        uint32 oStart = 0;
        uint32 oSeen = 0;
        uint32 oChanSeen = 0;  // bit 16: last tick we were seen channeling (a kicked channel is no fast kick of a cast)
        // attacker side
        std::unordered_map<uint64, MgEnemy> en;
        // per-fight counters (bit 128 summary)
        uint32 nReal = 0, nFake = 0, nHold = 0, nFakeStop = 0, nFakeThrough = 0;
        uint32 nFastKick = 0, nCommit = 0;
        uint32 nEarly = 0, nLate = 0, nSave = 0, nSkip = 0, nSaveKick = 0, nFakeSeen = 0;
    };

    std::mutex g_mgLock;
    std::unordered_map<uint64, MgState> g_mg;

    inline uint32 MgMode(Ctx const& c) { return uint32(Pm(c, PRM_MG_MODE)); }

    void MgSummary(Player* bot, MgState const& m)
    {
        if (!(m.nReal | m.nFake | m.nHold | m.nFastKick | m.nCommit | m.nEarly | m.nLate | m.nSave | m.nSkip | m.nFakeSeen))
            return;
        LOG_INFO("module", "[MG] summary {} | cast real {} fake {} hold {} fakeStop {} fakeThrough {} | kick early {} late {} save {} "
                 "skip {} saveKick {} | fakesSeen {} fastKicksTaken {} committed {}",
                 bot->GetName(), m.nReal, m.nFake, m.nHold, m.nFakeStop, m.nFakeThrough, m.nEarly, m.nLate, m.nSave, m.nSkip,
                 m.nSaveKick, m.nFakeSeen, m.nFastKick, m.nCommit);
    }

    // per bot, reset with the fight (same rule as BotState: arena instance / coach key, or 5 s without a tick)
    MgState& MgOf(Ctx& c)
    {
        MgState* m;
        {
            std::lock_guard<std::mutex> lock(g_mgLock);
            m = &g_mg[c.bot->GetGUID().GetRawValue()];
        }
        if (m->coachKey != c.s->coachKey || m->inst != c.s->instance || (m->lastMs && c.now - m->lastMs > 5000))
        {
            if (MgMode(c) & MG_LOG)
                MgSummary(c.bot, *m);
            *m = MgState();
            m->coachKey = c.s->coachKey;
            m->inst = c.s->instance;
        }
        m->lastMs = c.now;
        return *m;
    }

    uint32 MgCastStart(Ctx const& c, Spell* sp)
    {
        int32 done = int32(sp->GetCastTime()) - sp->GetCastTimeRemaining();
        return c.now - uint32(std::max(done, 0));
    }

    inline uint32 MgAbsDiff(uint32 a, uint32 b) { return a > b ? a - b : b - a; }

    // our running cast is the one a REAL / FAKE roll was bound to
    bool MgOwnCast(Ctx& c, Spell* cs)
    {
        if (!cs || !(MgMode(c) & (MG_HEAL | MG_DPS)))
            return false;
        MgState& m = MgOf(c);
        return m.bSpell && m.bSpell == cs->GetSpellInfo()->Id && MgAbsDiff(MgCastStart(c, cs), m.bStart) < 300;
    }

    // Caster side. thr = an enemy whose ready interrupt reaches a cast of castMs. true = start / keep the cast anyway
    // (REAL or FAKE roll), false = the old rule (hold / cancel).
    bool MgCastGate(Ctx& c, Player* thr, uint32 castMs, bool healer)
    {
        uint32 const mode = MgMode(c);
        if (!thr || !(mode & (healer ? MG_HEAL : MG_DPS)))
            return false;
        Player* bot = c.bot;
        MgState& m = MgOf(c);
        if (Spell* cs = bot->GetCurrentSpell(CURRENT_GENERIC_SPELL))
            if (cs->getState() == SPELL_STATE_PREPARING && MgOwnCast(c, cs))
                return true;  // the bound cast runs; a FAKE one is stopped in MindGamesTick
        if (c.now < m.rollUntil)
            return m.roll == MGR_REAL || m.roll == MGR_FAKE;
        float realW = std::max(0.0f, Pm(c, PRM_MG_REAL_W));
        float fakeW = std::max(0.0f, Pm(c, PRM_MG_FAKE_W));
        float holdW = std::max(0.0f, Pm(c, PRM_MG_HOLD_W));
        bool fast = false;
        if (mode & MG_KICKREAD)
        {
            auto it = m.en.find(thr->GetGUID().GetRawValue());
            if (it != m.en.end() && it->second.fastKicks >= uint8(Pm(c, PRM_MG_FAST_N)))
            {
                // a fake cannot beat this kicker: keep a little real / fake (not fully predictable), the rest holds
                float const keep = std::clamp(Pm(c, PRM_MG_FAST_KEEP), 0.0f, 100.0f) / 100.0f;
                holdW += (realW + fakeW) * (1.0f - keep);
                realW *= keep;
                fakeW *= keep;
                fast = true;
            }
        }
        if (healer)
        {
            float lh = 100.0f;
            for (Player* a : c.allies)
                lh = std::min(lh, Hp(a));
            if (lh < Pm(c, PRM_MG_URGENT_HP))
            {
                holdW = 0.0f;  // a heal is needed now: real or fake, never stand still
                if (Pm(c, PRM_MG_URGENT_REAL) > 0.5f)
                    fakeW = 0.0f;  // mg.urgent_real: and never a fake - the teammate dies during the bait
                // mg.urgent_juke (Fable 2026-11-30: vs DK teams 79% of urgent real heals into a ready kick were kicked,
                // a fake drew the kick 49-73%): the first roll per ready kick is one fake, at most one per 3 s, then real
                if (Pm(c, PRM_MG_URGENT_JUKE) > 0.5f && c.now - m.jukeMs >= 3000)
                {
                    m.jukeMs = c.now ? c.now : 1;
                    m.roll = MGR_FAKE;
                    m.rollHealer = healer;
                    m.rollUntil = c.now + 400u;
                    ++m.nFake;
                    return true;
                }
                if (Pm(c, PRM_MG_URGENT_JUKE) > 0.5f)
                    fakeW = 0.0f, holdW = 0.0f;
            }
        }
        float const sum = realW + fakeW + holdW;
        if (sum <= 0.0f)
            return false;
        float const r = frand(0.0f, sum);
        m.roll = r < realW ? MGR_REAL : (r < realW + fakeW ? MGR_FAKE : MGR_HOLD);
        m.rollHealer = healer;
        // a REAL / FAKE roll is good for the cast that starts in the next 400 ms; a HOLD for 700 ms (then a new roll)
        m.rollUntil = c.now + (m.roll == MGR_HOLD ? 700u : 400u);
        (m.roll == MGR_REAL ? m.nReal : m.roll == MGR_FAKE ? m.nFake : m.nHold)++;
        if (mode & MG_LOG)
            LOG_INFO("module", "[MG] {} cast roll {} vs {} ({} ms cast){}", bot->GetName(),
                     m.roll == MGR_REAL ? "real" : m.roll == MGR_FAKE ? "fake" : "hold", thr->GetName(), castMs,
                     fast ? " fast kicker" : "");
        return m.roll != MGR_HOLD;
    }

    // the threat a caller should still respect after the roll (nullptr = cast / keep casting)
    Player* MgThreat(Ctx& c, Player* thr, uint32 castMs, bool healer)
    {
        return thr && MgCastGate(c, thr, castMs, healer) ? nullptr : thr;
    }

    // one of our interrupts went out in the last ~700 ms: an enemy cast that ended now was kicked
    bool MgTeamJustKicked(Ctx& c)
    {
        for (Player* a : c.allies)
        {
            for (uint32 id : INTERRUPTS)
            {
                if (!a->HasSpell(id))
                    continue;
                SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
                uint32 cd = si ? std::max(si->RecoveryTime, si->CategoryRecoveryTime) : 0;
                uint32 delay = a->GetSpellCooldownDelay(id);
                if (cd && delay && delay + 700 >= cd)
                    return true;
            }
            // (a Felhunter's Spell Lock is not seen here - creatures expose no cooldown delay; its 3 s silence aura on
            // the enemy is caught by the silence check of the caller)
        }
        return false;
    }

    // How much an enemy cast matters (see the header): 0 filler .. 3 always kick.
    int MgImportance(Ctx& c, Player* e, Spell* sp)
    {
        SpellInfo const* esi = sp->GetSpellInfo();
        Unit* t = sp->m_targets.GetUnitTarget();
        if (BtPvp::IsCcSpell(esi))
        {
            Player* tp = t ? t->ToPlayer() : nullptr;
            bool ourHealer = tp && IsHealerP(tp) && std::find(c.allies.begin(), c.allies.end(), tp) != c.allies.end();
            return ourHealer ? 3 : 2;
        }
        if (esi->IsPositive())
        {
            float h = Hp(t && t->IsAlive() ? t : e);
            return h < Pm(c, PRM_MG_BIG_HP) ? 3 : (h < Pm(c, PRM_MG_FILLER_HP) ? 2 : 0);
        }
        return IsHealerP(e) ? 0 : 1;
    }

    // Attacker side: enemy e is casting sp and a caller is about to interrupt it. true = kick now.
    bool MgKickGate(Ctx& c, Player* e, Spell* sp)
    {
        uint32 const mode = MgMode(c);
        if (!(mode & (MG_KICK | MG_COMMIT)) || !e || !sp)
            return true;
        SpellInfo const* esi = sp->GetSpellInfo();
        if (esi->IsChanneled())
            return true;  // a channel has no "end of the cast" to wait for (Penance, Drain Life ...): as before
        MgState& m = MgOf(c);
        MgEnemy& r = m.en[e->GetGUID().GetRawValue()];
        uint32 const start = MgCastStart(c, sp);
        int32 const left = sp->GetCastTimeRemaining();
        if (r.spell != esi->Id || MgAbsDiff(start, r.startMs) >= 300)
        {
            r.spell = esi->Id;
            r.startMs = start;
            r.dec = MGK_NONE;
        }
        r.seenMs = c.now;
        r.left = left;
        int const imp = MgImportance(c, e, sp);
        if (r.dec == MGK_NONE)
        {
            float const saveW = std::max(0.0f, Pm(c, PRM_MG_SAVE_W));
            float const skipW = std::max(0.0f, Pm(c, PRM_MG_SKIP_W));
            float pass = imp >= 3 ? 0.0f : imp == 2 ? (saveW + skipW) / 6.0f : imp == 1 ? (saveW + skipW) / 2.0f : saveW + skipW;
            if (!(mode & MG_KICK))
                pass = 0.0f;  // bit 32 alone: the human reaction only
            pass = std::min(pass, 95.0f);
            if (pass > 0.0f && frand(0.0f, 100.0f) < pass)
                r.dec = frand(0.0f, saveW + skipW) < saveW ? MGK_SAVE : MGK_SKIP;
            else
            {
                float lateP = (mode & MG_KICK) ? Pm(c, PRM_MG_LATE_W) : 0.0f;
                if ((mode & MG_FAKEAWARE) && (mode & MG_KICK))
                    lateP += Pm(c, PRM_MG_FAKE_LATE) * float(std::min<uint8>(r.fakes, 5));
                lateP = std::min(lateP, 90.0f);
                uint32 const lmin = uint32(Pm(c, PRM_MG_LATE_MIN_MS));
                uint32 const lmax = std::max(lmin, uint32(Pm(c, PRM_MG_LATE_MAX_MS)));
                r.lateLeft = int32(urand(lmin, lmax));
                // too little of the cast left for a late kick to mean anything: early
                if (int32(sp->GetCastTime()) < r.lateLeft + 700)
                    lateP = 0.0f;
                r.dec = frand(0.0f, 100.0f) < lateP ? MGK_LATE : MGK_EARLY;
                bool const human = mode & MG_COMMIT;
                uint32 const rmin = uint32(Pm(c, human ? PRM_MG_HREACT_MIN_MS : PRM_MG_REACT_MIN_MS));
                uint32 const rmax = uint32(Pm(c, human ? PRM_MG_HREACT_MAX_MS : PRM_MG_REACT_MAX_MS));
                r.kickAtMs = r.startMs + urand(rmin, std::max(rmin, rmax));
                uint32 const cmin = uint32(Pm(c, PRM_MG_COMMIT_MIN_MS));
                r.commitMs = human ? urand(cmin, std::max(cmin, uint32(Pm(c, PRM_MG_COMMIT_MAX_MS)))) : 0;
            }
            (r.dec == MGK_EARLY ? m.nEarly : r.dec == MGK_LATE ? m.nLate : r.dec == MGK_SAVE ? m.nSave : m.nSkip)++;
            if (mode & MG_LOG)
                LOG_INFO("module", "[MG] {} kick roll {} on {} spell {} imp {} fakes {} left {}", c.bot->GetName(),
                         r.dec == MGK_EARLY ? "early" : r.dec == MGK_LATE ? "late" : r.dec == MGK_SAVE ? "save" : "skip",
                         e->GetName(), esi->Id, imp, uint32(r.fakes), left);
        }
        switch (r.dec)
        {
            case MGK_EARLY:
                return c.now >= r.kickAtMs;
            case MGK_LATE:
                // a cast that turned into a must-stop (the heal target dropped) is not waited on any more
                return left <= r.lateLeft || (imp >= 3 && c.now >= r.kickAtMs && left <= r.lateLeft + 400);
            case MGK_SAVE:
            case MGK_SKIP:
                if (imp >= (r.dec == MGK_SAVE ? 2 : 3))
                {
                    r.dec = MGK_EARLY;
                    r.kickAtMs = c.now;
                    ++m.nSaveKick;
                    if (mode & MG_LOG)
                        LOG_INFO("module", "[MG] {} kick after all on {} spell {} (imp {})", c.bot->GetName(), e->GetName(), esi->Id, imp);
                    return true;
                }
                return false;
            default:
                return true;
        }
    }

    // bit 32: the EARLY kick that was on its way when e stopped its cast goes out anyway (a human's finger was already
    // moving) - spent on a caster that no longer casts. Our own interrupt spells only (no pet Spell Lock), never the 2 min
    // Strangulate, never while we cast ourselves.
    void MgCommitKick(Ctx& c, Player* e, MgEnemy& r)
    {
        Player* bot = c.bot;
        r.dec = MGK_NONE;
        Spell* own = bot->GetCurrentSpell(CURRENT_GENERIC_SPELL);
        if ((own && own->getState() != SPELL_STATE_DELAYED) || bot->GetCurrentSpell(CURRENT_CHANNELED_SPELL) || !e->IsAlive())
            return;
        for (uint32 id : INTERRUPTS)
        {
            if (id == 47476 || !bot->HasSpell(id) || bot->HasSpellCooldown(id))
                continue;
            SpellCastResult const res = bot->CastSpell(e, id, false);
            if (res != SPELL_CAST_OK)
            {
                if (MgMode(c) & MG_LOG)
                    LOG_INFO("module", "[MG] {} kick commit on {} failed (spell {}, result {})", bot->GetName(), e->GetName(), id,
                             uint32(res));
                continue;
            }
            ++MgOf(c).nCommit;
            Act(c, "mg: kick committed - baited by a fake cast");
            if (MgMode(c) & MG_LOG)
                LOG_INFO("module", "[MG] {} kick committed on {} (spell {}) - baited", bot->GetName(), e->GetName(), id);
            return;
        }
    }

    // Once per brain tick (BrainImpl, after the world model): bind a rolled cast that started, stop a FAKE cast when its
    // time comes, count the enemies' fake casts.
    void MindGamesTick(Ctx& c)
    {
        uint32 const mode = MgMode(c);
        if (!mode)
            return;
        Player* bot = c.bot;
        MgState& m = MgOf(c);

        if (mode & (MG_HEAL | MG_DPS))
        {
            Spell* cs = bot->GetCurrentSpell(CURRENT_GENERIC_SPELL);
            if (cs && cs->getState() == SPELL_STATE_PREPARING)
            {
                int32 const left = cs->GetCastTimeRemaining();
                bool bound = MgOwnCast(c, cs);
                if (!bound && (m.roll == MGR_REAL || m.roll == MGR_FAKE) && c.now < m.rollUntil + 200 && cs->GetCastTime() >= 1000)
                {
                    m.bSpell = cs->GetSpellInfo()->Id;
                    m.bStart = MgCastStart(c, cs);
                    m.bFake = m.roll == MGR_FAKE;
                    m.bHealer = m.rollHealer;
                    uint32 const fmin = uint32(Pm(c, PRM_MG_FAKE_MIN_MS));
                    m.bCancelAt = m.bStart + urand(fmin, std::max(fmin, uint32(Pm(c, PRM_MG_FAKE_MAX_MS))));
                    m.roll = MGR_NONE;
                    m.rollUntil = 0;
                    bound = true;
                    Act(c, m.bFake ? "mg: fake cast" : "mg: real cast into the kick");
                }
                if (bound && m.bFake && c.now >= m.bCancelAt && left > 150)
                {
                    // the kicker still reaches us with its interrupt ready: stop (no GCD lost); else the cast goes on
                    Player* thr = InterruptThreat(c, uint32(left), m.bHealer);
                    if (thr && !m.bHealer && Dist(bot, thr) > 10.0f)
                        thr = nullptr;  // as KickThreat for DPS casters
                    if (thr)
                    {
                        bot->InterruptSpell(CURRENT_GENERIC_SPELL);
                        ++m.nFakeStop;
                        m.bSpell = 0;
                        Act(c, "mg: fake cast - stop");
                        if (mode & MG_LOG)
                            LOG_INFO("module", "[MG] {} fake stop {} ms in, {} ms left, kicker {}", bot->GetName(),
                                     c.now - m.bStart, left, thr->GetName());
                    }
                    else
                    {
                        m.bFake = false;
                        ++m.nFakeThrough;
                        Act(c, "mg: fake cast - goes through (kick spent / out of reach)");
                    }
                }
            }
            else if (m.bSpell && !cs)
                m.bSpell = 0;
        }

        if (mode & MG_KICKREAD)
        {
            Spell* cs = bot->GetCurrentSpell(CURRENT_GENERIC_SPELL);
            bool const casting = cs && cs->getState() == SPELL_STATE_PREPARING && cs->GetCastTime() >= 1000;
            uint32 const id = casting ? cs->GetSpellInfo()->Id : 0;
            uint32 const st = casting ? MgCastStart(c, cs) : 0;
            // An enemy interrupt that went out since the last ticks at us (its target): a fast kick unless the cast we
            // were last seen on had already run mg.fake_min_ms. The old AI kicks ~100 ms in, often inside one brain tick:
            // our cast is then never seen at all (started after this tick ran, gone before the next one) - so the kick
            // is read from the kicker's cooldown, not from our cast.
            uint32 const fmin = uint32(Pm(c, PRM_MG_FAKE_MIN_MS));
            for (Player* e : c.enemies)
            {
                if (e->GetTarget() != bot->GetGUID())
                    continue;
                for (uint32 kid : INTERRUPTS)
                {
                    if (!e->HasSpell(kid))
                        continue;
                    SpellInfo const* si = sSpellMgr->GetSpellInfo(kid);
                    uint32 const cd = si ? std::max(si->RecoveryTime, si->CategoryRecoveryTime) : 0;
                    uint32 const delay = e->GetSpellCooldownDelay(kid);
                    if (!cd || !delay || delay + 400 < cd)
                        continue;
                    uint32 const kickAt = c.now - std::min(cd - delay, c.now);
                    MgEnemy& r = m.en[e->GetGUID().GetRawValue()];
                    if (r.kickSeenMs && MgAbsDiff(kickAt, r.kickSeenMs) < 1500)
                        break;  // this kick is already counted
                    r.kickSeenMs = kickAt;
                    if (m.oChanSeen && c.now - m.oChanSeen < 500)
                        break;  // it stopped a channel of ours (Penance, Mind Flay ...): not a cast read
                    bool const seen = m.oSpell && c.now - m.oSeen < 500;
                    uint32 const ran = seen ? m.oSeen - m.oStart : 0;
                    if (ran < fmin)
                    {
                        if (r.fastKicks < 250)
                            ++r.fastKicks;
                        ++m.nFastKick;
                        if (mode & MG_LOG)
                            LOG_INFO("module", "[MG] {} kicked fast by {} ({} ms into {}), fastKicks {}", bot->GetName(),
                                     e->GetName(), ran, seen ? "a seen cast" : "an unseen cast", uint32(r.fastKicks));
                    }
                    break;
                }
            }
            if (bot->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
                m.oChanSeen = c.now;
            if (m.oSpell && !(casting && id == m.oSpell && MgAbsDiff(st, m.oStart) < 300))
                m.oSpell = 0;
            if (casting)
            {
                if (!m.oSpell)
                {
                    m.oSpell = id;
                    m.oStart = st;
                }
                m.oSeen = c.now;
            }
        }

        if (mode & (MG_KICK | MG_FAKEAWARE | MG_COMMIT))
        {
            for (Player* e : c.enemies)
            {
                MgEnemy& r = m.en[e->GetGUID().GetRawValue()];
                Spell* sp = e->GetCurrentSpell(CURRENT_GENERIC_SPELL);
                bool const casting = sp && sp->getState() == SPELL_STATE_PREPARING && sp->GetCastTime() >= 1000;
                uint32 const id = casting ? sp->GetSpellInfo()->Id : 0;
                uint32 const st = casting ? MgCastStart(c, sp) : 0;
                if (r.spell && !(casting && id == r.spell && MgAbsDiff(st, r.startMs) < 300))
                {
                    // the watched cast is gone with more than 250 ms still to go: it was stopped, and not by us
                    int32 const expLeft = r.left - int32(c.now - r.seenMs);
                    // bit 32: only a cast we were deciding a kick on (r.dec set) counts - bench tune1: 1593 "fakes" in 32
                    // matches, 950 of them casts 16 yd away we never meant to kick, and they pushed every kick LATE
                    if (expLeft > 250 && !Controlled(e) && !e->HasAuraType(SPELL_AURA_MOD_SILENCE) &&
                        !e->HasAuraType(SPELL_AURA_MOD_PACIFY_SILENCE) && !MgTeamJustKicked(c) &&
                        (!(mode & MG_COMMIT) || r.dec != MGK_NONE))
                    {
                        if (r.fakes < 250)
                            ++r.fakes;
                        ++m.nFakeSeen;
                        if (mode & MG_LOG)
                            LOG_INFO("module", "[MG] {} sees a fake cast of {} (spell {}, {} ms left), fakes {} | our dec {} kick due {} ms "
                                     "commit {} dist {:.1f}", bot->GetName(), e->GetName(), r.spell, expLeft, uint32(r.fakes),
                                     uint32(r.dec), int32(r.kickAtMs - c.now), r.commitMs, Dist(bot, e));
                        // bit 32: our EARLY kick was on its way (due within the commit window of the stop): it goes out
                        if ((mode & MG_COMMIT) && r.dec == MGK_EARLY && r.commitMs && r.kickAtMs + 100 >= c.now &&
                            r.kickAtMs <= c.now - 50 + r.commitMs)
                            MgCommitKick(c, e, r);
                    }
                    r.spell = 0;
                    r.dec = MGK_NONE;
                }
                if (casting)
                {
                    if (!r.spell)
                    {
                        r.spell = id;
                        r.startMs = st;
                        r.dec = MGK_NONE;
                    }
                    r.seenMs = c.now;
                    r.left = sp->GetCastTimeRemaining();
                }
            }
        }
    }
}  // namespace BrainImpl
