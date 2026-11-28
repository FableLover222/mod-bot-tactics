/*
 * mod-bot-tactics - PvP brain: team CC chain, key team.cc_chain (default 0).
 *
 * Owner 2026-11-27: "If I Blind the priest, the priest uses his trinket. Why doesn't the mage Polymorph him? Never.
 * Where is the team play?" Nothing in the brain reacted to an enemy breaking our CC. Here: an enemy that just used its
 * medallion / Every Man for Himself / Will of the Forsaken (seen cast, Core.h SeenCdLeft) while one of our CCs or
 * stuns held it, and is free now, gets the next CC from one teammate that has its CC ready (Polymorph, Fear, Hex,
 * Cyclone, Repentance, Psychic Horror, Strangulate ... = the kit's ccHealer / ccShort), with diminishing returns
 * allowing it. A human-like gap first (team.cc_chain_react_ms after the break), at most team.cc_chain_window_ms after
 * it. One teammate per enemy (coach ccPending, also keeps our damage off the new CC). Not on our kill target: the
 * trinket there is answered by damage. Symmetric: every brain bot, the owner's team and the enemy alike.
 */

namespace BrainImpl
{
    // ms since e used a CC break (0 = none within its cooldown)
    uint32 TeamBreakAgo(Player* e)
    {
        uint32 best = 0;
        for (uint32 id : {uint32(PVP_TRINKET), uint32(WOTF)})
            if (uint32 left = SeenCdLeft(e, id))
            {
                uint32 const ago = left < 120000u ? 120000u - left : 0u;
                if (!best || ago < best)
                    best = ago ? ago : 1u;
            }
        return best;
    }

    bool TeamCcChain(Ctx& c, Kit const* k)
    {
        if (!k || Pm(c, PRM_TEAM_CC_CHAIN) < 0.5f || !c.bg || !c.bg->isArena() || c.bot->duel)
            return false;
        Player* bot = c.bot;
        if (Controlled(bot) || bot->HasAuraType(SPELL_AURA_MOD_SILENCE))
            return false;
        uint32 const react = uint32(Pm(c, PRM_TEAM_CC_CHAIN_REACT_MS));
        uint32 const window = uint32(Pm(c, PRM_TEAM_CC_CHAIN_WINDOW_MS));
        for (Player* e : c.enemies)
        {
            uint32 const ago = TeamBreakAgo(e);
            if (!ago || ago < react || ago > window)
                continue;
            if (c.co->kill == e->GetGUID() || Controlled(e) || InBreakableCc(e) || DamageImmune(e))
                continue;
            if (c.co->ccPending == e->GetGUID() && c.now - c.co->ccPendingMs < 2500)
                continue;  // a teammate is on it
            if (Dist(bot, e) > 36.0f || !Los(bot, e))
                continue;
            for (uint32 id : {k->ccHealer[0], k->ccHealer[1], k->ccHealer[2], k->ccShort})
            {
                if (!id)
                    continue;
                uint32 const r = Rank(c, id);
                if (!r || !Ready(c, r) || !BtPvp::DrAllows(e, r))
                    continue;
                SpellInfo const* si = sSpellMgr->GetSpellInfo(r);
                if (si && (si->AuraInterruptFlags & AURA_INTERRUPT_FLAG_TAKE_DAMAGE) && BtPvp::HasDamageOverTime(e))
                    continue;  // Polymorph / Hex / Repentance break on the next DoT tick
                if (Cast(c, e, id, "cc chain (enemy broke our cc)"))
                {
                    c.co->ccPending = e->GetGUID();
                    c.co->ccPendingMs = c.now;
                    return true;
                }
            }
        }
        return false;
    }

    // team.pet_peel (bench 2026-11-29, 317 matches vs Ret/DK/RSham and BM/DK/Disc: our Resto shaman died first in 84-90%,
    // at ~40 s; the DK ghoul's Gnaw stunned it in 205 of 232 death windows and none of our peels looked at pets - CtlPeel
    // and PressCount only take enemy players). An enemy pet (DK ghoul, hunter pet, felguard) in melee on our healer below
    // team.pet_peel_hp: the warlock Fears it (a pet has no trinket; its own DR), Death Coil when Fear cannot go; one bot per
    // pet (coach ccPending). Symmetric: every warlock, both teams.
    bool TeamPetPeel(Ctx& c)
    {
        float const line = Pm(c, PRM_TEAM_PET_PEEL_HP);
        if (line <= 0.0f || !c.bg || !c.bg->isArena() || c.bot->getClass() != CLASS_WARLOCK)
            return false;
        Player* bot = c.bot;
        Player* h = c.healer;
        if (!h || h == bot || !h->IsAlive() || Hp(h) >= line || Controlled(bot) || bot->HasAuraType(SPELL_AURA_MOD_SILENCE) ||
            Casting(bot))
            return false;
        for (Player* e : c.enemies)
        {
            Pet* p = e->GetPet();
            if (!p || !p->IsAlive() || p->GetVictim() != h || Dist(p, h) > 5.0f)
                continue;
            if (Controlled(p) || InBreakableCc(p) || DamageImmune(p) || FearImmune(p) || !Los(bot, p))
                continue;
            if (c.co->ccPending == p->GetGUID() && c.now - c.co->ccPendingMs < 2500)
                continue;
            uint32 const fear = Rank(c, 5782);
            if (fear && Ready(c, fear) && BtPvp::DrAllows(p, fear) && Dist(bot, p) < 29.0f && !p->IsImmunedToSpell(sSpellMgr->GetSpellInfo(fear)) &&
                (!KickThreat(c, CastMsOf(c, 5782) + 200)) && Cast(c, p, 5782, "pet peel: fear (on our healer)"))
            {
                c.co->ccPending = p->GetGUID();
                c.co->ccPendingMs = c.now;
                return true;
            }
            uint32 const coil = Rank(c, 6789);
            if (coil && Ready(c, coil) && Hp(h) < line - 25.0f && BtPvp::DrAllows(p, coil) && Dist(bot, p) < 29.0f &&
                Cast(c, p, 6789, "pet peel: death coil (on our healer)"))
            {
                c.co->ccPending = p->GetGUID();
                c.co->ccPendingMs = c.now;
                return true;
            }
        }
        return false;
    }

    // team.lock (HEALER_LOCKDOWN_DESIGN.md, Fable 2026-11-28): peel first - a teammate below team.lock_peel_hp, two enemies on
    // one of ours, or our healer hard-CC'd
    bool LockPeelFirst(Ctx& c)
    {
        float const peel = Pm(c, PRM_TEAM_LOCK_PEEL_HP);
        // (v3, team.lock bit 32: two enemies on a teammate above 70% blocked the cycle ~22% of the warlock's time - q20)
        bool const v3 = uint32(Pm(c, PRM_TEAM_LOCK)) & 32u;
        for (Player* a : c.allies)
        {
            if (!a->IsAlive())
                continue;
            if (Hp(a) < peel || (PressCount(c, a) >= 2 && (!v3 || Hp(a) < 70.0f)) || (IsHealerP(a) && Controlled(a)))
                return true;
        }
        return false;
    }

    // a free shaman of ours can Hex h now (the warlock's Fear waits for it: Hex first in the cycle)
    bool LockHexDue(Ctx& c, Player* h)
    {
        if (h->getClass() == CLASS_DRUID && h->GetShapeshiftForm() != FORM_NONE)
            return false;  // a shapeshifted druid is immune to Hex (polymorph mechanic)
        for (Player* a : c.allies)
        {
            if (a->getClass() != CLASS_SHAMAN || !a->IsAlive() || Controlled(a) || a->HasAuraType(SPELL_AURA_MOD_SILENCE))
                continue;
            for (uint32 id : {51514u})
                if (a->HasSpell(id) && !a->HasSpellCooldown(id) && Dist(a, h) < 30.0f && a->IsWithinLOSInMap(h) &&
                    BtPvp::DrAllows(h, id) && !BtPvp::HasDamageOverTime(h))
                    return true;
        }
        return false;
    }

    // per-bot memory of the lockdown (thread_local: a bot ticks on its map's thread)
    struct TeamLockMem
    {
        uint32 freeSince = 0;  // when the lock target was last seen free of our hard CC (0 = it is CC'd now)
    };
    TeamLockMem& LockdownOf(Ctx& c)
    {
        thread_local std::unordered_map<uint64, TeamLockMem> m;
        return m[c.bot->GetGUID().GetRawValue()];
    }

    // team.lock bit 4: the cycle on the lock target - shaman Hex, then warlock Fear (full, then half), the priest's Scream only
    // when no warlock can Fear and the healer already stands in its reach. Each link lands as the last CC ends (CtlTry).
    bool TeamLockdown(Ctx& c)
    {
        if (!TeamLockActive(c) || !c.bg || !c.bg->isArena() || c.bot->duel)
            return false;
        Player* bot = c.bot;
        if (Controlled(bot) || bot->HasAuraType(SPELL_AURA_MOD_SILENCE) || LockPeelFirst(c))
            return false;
        Player* h = ObjectAccessor::FindPlayer(c.co->lockTgt);
        if (!h || !h->IsAlive() || std::find(c.enemies.begin(), c.enemies.end(), h) == c.enemies.end())
            return false;
        Player* kill = c.co->kill ? ObjectAccessor::FindPlayer(c.co->kill) : nullptr;
        switch (bot->getClass())
        {
            case CLASS_SHAMAN:
            {
                CtlSpell const hex = {51514, CF_OFF | CF_NODOT, 0.0f};
                return CtlTry(c, h, hex, kill, false, "lock: healer") == 1;
            }
            case CLASS_WARLOCK:
            {
                // (v2, bench q18: waiting for a Hex the busy shaman never cast halved our healer Fear - 8.1 -> 4.0 s per
                // match): the Fear waits for the shaman's Hex only the first 1.5 s the healer is free of our CC
                TeamLockMem& lm2 = LockdownOf(c);
                if (HardCcLeft(h) > 0)
                    lm2.freeSince = 0;
                else if (!lm2.freeSince)
                    lm2.freeSince = c.now;
                if (LockHexDue(c, h) && lm2.freeSince && c.now - lm2.freeSince < 1500)
                    return false;
                if (TremorNear(c, h))
                    return false;  // team.tremor_fear: the totem breaks it at once
                CtlSpell const fear = {5782, CF_OFF | CF_FEAR | CF_NODOT, 0.0f};
                return CtlTry(c, h, fear, kill, false, "lock: healer") == 1;
            }
            case CLASS_PRIEST:
            {
                for (Player* a : c.allies)
                    if (a->getClass() == CLASS_WARLOCK && a->IsAlive() && !Controlled(a) && !a->HasAuraType(SPELL_AURA_MOD_SILENCE))
                        return false;
                if (TremorNear(c, h))
                    return false;
                CtlSpell const scream = {8122, CF_OFF | CF_FEAR | CF_SELFAOE | CF_SHORT | CF_NODOT, 8.0f};
                return CtlTry(c, h, scream, kill, false, "lock: healer") == 1;
            }
            default:
                return false;
        }
    }
}  // namespace BrainImpl
