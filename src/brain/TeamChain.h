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
}  // namespace BrainImpl
