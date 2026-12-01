/*
 * mod-bot-tactics - PvP brain: arena team cohesion (team.leash, team.healer_range).
 *
 * Owner 2026-11-24: a Sapped enemy's teammate runs too far away to kill, and the healer cannot heal its companion.
 * Replays (parena_20261124_*): an enemy DPS was > 40 yd from its own healer in 59% of the samples of a Holy paladin
 * team, 40% of a Resto shaman team, 0-2% with Disc (RoleHealer.h walks to its partner). Neither the DPS roles (chase /
 * approach regardless of the healer) nor the old playerbots healer AI have a partner range rule.
 *
 *   team.leash         DPS (brain role layers AND old AI): beyond team.leash_yd from our living healer, or out of its
 *                      sight beyond 20 yd, walk back until inside team.leash_stop_yd with sight. Not while the victim is
 *                      below 25% (finish the kill), the healer has been in hard CC for > 4 s, or a cast is running.
 *   team.healer_range  healer of any spec: the most hurt teammate (immune ones last) beyond team.healer_yd or out of
 *                      sight beyond 18 yd -> walk to it. Not while a melee player is on us (the kite logic wins), a cast
 *                      is running, or another ally in reach is below 55%.
 *
 * CohesionStep runs from the brain Hook (before the role tick) for brain-driven bots, and from CohesionOld for bots the
 * brain does not drive (old AI): the Hook wrapper calls it when the brain handed the tick back. Arena only, default off.
 */

namespace BrainImpl
{
    inline bool CohCasting(Player* bot)
    {
        return bot->IsNonMeleeSpellCast(false, false, true);
    }

    // true = a walk order is out this tick (the caller skips its role tick)
    bool CohesionStep(Ctx& c)
    {
        Player* bot = c.bot;
        BotState& s = *c.s;
        bool const leash = Pm(c, PRM_TEAM_LEASH) > 0.5f;
        bool const hrange = Pm(c, PRM_TEAM_HEALER_RANGE) > 0.5f;
        if (!leash && !hrange)
            return false;
        if (Rooted(bot) || Controlled(bot) || ForcedMove(c) || bot->IsMounted() || !bot->IsAlive())
            return false;
        bool const amHealer = IsHealerP(bot);
        bool const hwFix = amHealer && Pm(c, PRM_CORE_HEAL_WALK_FIX) > 0.5f;

        Player* goal = nullptr;  // whom we walk to
        float farYd = 0.0f, stop = 0.0f, noLosFrom = 0.0f;
        if (amHealer)
        {
            if (!hrange || c.allies.size() < 2)
                return false;
            // most hurt teammate; one in Ice Block / Divine Shield counts last (pre-position when nobody else is left)
            Player* worst = nullptr;
            float worstHp = 1000.0f;
            for (Player* a : c.allies)
            {
                if (a == bot)
                    continue;
                float h = Hp(a) + (DamageImmune(a) ? 200.0f : 0.0f);
                if (h < worstHp)
                {
                    worstHp = h;
                    worst = a;
                }
            }
            goal = worst;
            farYd = Pm(c, PRM_TEAM_HEALER_YD);
            stop = std::min(28.0f, farYd - 6.0f);
            noLosFrom = 18.0f;
            // team.healer_reach bit 2: nobody hurt and a teammate steps into reach of the enemy healer (it stays within
            // 38 yd of us) - follow to 24 yd so the next heal and our own short tools are in reach
            if ((uint32(Pm(c, PRM_TEAM_HEALER_REACH)) & 2u) && worst && worstHp >= Pm(c, PRM_TEAM_HEALER_REACH_HP) &&
                Hp(bot) >= Pm(c, PRM_TEAM_HEALER_REACH_HP))
                for (Player* a : c.allies)
                    if (a != bot && !IsHealerP(a) && int32(StateOf(a).reachUntil - c.now) > 0)
                    {
                        goal = a;
                        farYd = 30.0f;
                        stop = 24.0f;
                        break;
                    }
            // a melee player on us: the role layer's kite wins
            for (Unit* at : bot->getAttackers())
                if (at->GetTypeId() == TYPEID_PLAYER && Dist(bot, at) < 8.0f)
                {
                    s.cohWalk = false;
                    return false;
                }
            // somebody else in reach needs us (core.heal_walk_fix: out to the heal reach, not 32 yd)
            float const reach = hwFix ? Pm(c, PRM_CORE_HEAL_WALK_YD) : 32.0f;
            for (Player* a : c.allies)
                if (a != bot && a != goal && Hp(a) < 55.0f && Dist(bot, a) < reach && bot->IsWithinLOSInMap(a))
                {
                    s.cohWalk = false;
                    return false;
                }
        }
        else
        {
            if (!leash)
                return false;
            Player* h = nullptr;
            for (Player* a : c.allies)
                if (a != bot && IsHealerP(a))
                    h = a;
            if (!h)
            {
                s.cohHealerCcSince = 0;
                s.cohWalk = false;
                return false;
            }
            // team.healer_reach: on the step into reach of the enemy healer the leash is 38 yd + sight (HealerReachStep
            // picks its spot inside that; the flag lapses 4 s after the rule stops holding)
            if (int32(s.reachUntil - c.now) > 0 && Dist(bot, h) < 40.0f && bot->IsWithinLOSInMap(h))
            {
                s.cohWalk = false;
                return false;
            }
            // healer in hard CC for > 4 s: nobody to stay with
            if (HardCcLeft(h) > 0 || Controlled(h))
            {
                if (!s.cohHealerCcSince)
                    s.cohHealerCcSince = c.now | 1;
            }
            else
                s.cohHealerCcSince = 0;
            if (s.cohHealerCcSince && c.now - s.cohHealerCcSince > 4000)
            {
                s.cohWalk = false;
                return false;
            }
            // finishing a kill
            if (Unit* v = bot->GetVictim())
                if (v->GetTypeId() == TYPEID_PLAYER && Hp(v) < 25.0f)
                {
                    s.cohWalk = false;
                    return false;
                }
            goal = h;
            farYd = Pm(c, PRM_TEAM_LEASH_YD);
            stop = std::min(Pm(c, PRM_TEAM_LEASH_STOP_YD), farYd - 4.0f);
            noLosFrom = 20.0f;
        }
        if (!goal || goal == bot || !goal->IsInWorld() || goal->GetMap() != bot->GetMap())
            return false;

        float const d = Dist(bot, goal);
        bool const los = d < 12.0f || bot->IsWithinLOSInMap(goal);
        // core.heal_walk_fix (HEALWALK_GEAR_R1.md, W5): a hurt goal within heal reach and in sight gets a heal, not a
        // walk. Before, the walk started at > team.healer_yd and ran on to 28 yd; CohesionStep returned true on every
        // tick of it, so the heal layer never ran (Resto shaman: 0-3 heals on a dying warrior that was < 40 yd away).
        if (hwFix && los && d <= Pm(c, PRM_CORE_HEAL_WALK_YD) && Hp(goal) < Pm(c, PRM_CORE_HEAL_WALK_HP))
        {
            if (s.cohWalk)
            {
                s.cohWalk = false;
                StopMove(c);
                Act(c, "cohesion: walk stopped (goal in heal reach)");
            }
            return false;
        }
        if (s.cohWalk)
        {
            if (d <= stop && los)
            {
                s.cohWalk = false;
                StopMove(c);
                return false;
            }
            if (c.now - s.cohWalkStart > 8000)  // no progress: give up for a while
            {
                s.cohWalk = false;
                s.cohBlockUntil = c.now + 5000;
                return false;
            }
        }
        else
        {
            if (int32(s.cohBlockUntil - c.now) > 0)
                return false;
            if (!(d > farYd || (d > noLosFrom && !los)))
                return false;
            // a cast in progress is not broken for a walk (an instant caster re-checks next tick)
            if (CohCasting(bot))
                return false;
            s.cohWalk = true;
            s.cohWalkStart = c.now;
        }
        if (CohCasting(bot))
            return false;
        MoveTo(c, goal->GetPositionX(), goal->GetPositionY(), goal->GetPositionZ(),
               amHealer ? "cohesion: to hurt teammate" : "cohesion: back to healer");
        return true;
    }

    // Arena bots the brain does not drive (old playerbots AI): same rules, every 300 ms.
    bool CohesionOld(Player* bot, PlayerbotAI* ai, uint32 elapsed)
    {
        Battleground* bg = bot->GetBattleground();
        if (!bg || !bg->isArena() || bg->GetStatus() != STATUS_IN_PROGRESS || !bot->IsAlive() || bot->HasAura(27827))
            return false;
        BotState& s = StateOf(bot);
        uint32 inst = bg->GetInstanceID();
        if (s.cohInst != inst)
        {
            s.cohInst = inst;
            s.cohWalk = false;
            s.cohBlockUntil = 0;
            s.cohHealerCcSince = 0;
            s.cohAccum = 0;
        }
        s.cohAccum += elapsed;
        if (s.cohAccum < 300)
            return false;
        s.cohAccum = 0;
        std::atomic<float> const* pv = PrmRow(bot->GetGUID().GetRawValue(), bot->getClass(), AiFactory::GetPlayerSpecTab(bot));
        if (pv[PRM_TEAM_LEASH].load(std::memory_order_relaxed) < 0.5f &&
            pv[PRM_TEAM_HEALER_RANGE].load(std::memory_order_relaxed) < 0.5f)
            return false;
        Ctx c;
        c.bot = bot;
        c.ai = ai;
        c.bg = bg;
        c.s = &s;
        c.now = getMSTime();
        c.pv = pv;
        TeamId team = bot->GetBgTeamId();
        for (auto const& kv : bg->GetPlayers())
        {
            Player* p = kv.second;
            if (p && p->IsInWorld() && p->GetMap() == bot->GetMap() && p->IsAlive() && !p->HasAura(27827) &&
                p->GetBgTeamId() == team)
                c.allies.push_back(p);
        }
        return CohesionStep(c);
    }
}
