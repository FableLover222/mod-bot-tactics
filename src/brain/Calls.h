/*
 * mod-bot-tactics - PvP brain: the master's team calls (owner 2026-11-27: "you make the calls, the bots execute").
 *
 * Party chat commands from the bot's master (BrainImpl OnChatCommand), live for CALL_MS after they were given:
 *   "cc"   - CC the enemy healer now (not while it is the kill target): one teammate per target (coach ccPending),
 *            the kit's ccHealer list, then its short CC / stun.
 *   "peel" - CC the enemy beating on our healer now (else the one on the master): the kit's short CC first, then the
 *            ccHealer list / stun. Psychic Scream / Frost Nova style spells need the bot in their reach.
 * Each bot answers a call once. Diminishing returns, immunity, our own breakable CC and a DoT under a breakable CC
 * are respected, like the CC chain (TeamChain.h).
 */

namespace BrainImpl
{
    constexpr uint32 CALL_MS = 4000;

    bool TeamCallCast(Ctx& c, Player* e, Kit const* k, bool peel, char const* why)
    {
        uint32 const healerList[4] = {k->ccHealer[0], k->ccHealer[1], k->ccHealer[2], k->ccShort};
        uint32 const peelList[5] = {k->ccShort, k->ccHealer[0], k->ccHealer[1], k->ccHealer[2], k->stun};
        uint32 const* ids = peel ? peelList : healerList;
        int const n = peel ? 5 : 4;
        for (int i = 0; i < n; ++i)
        {
            uint32 const id = ids[i];
            if (!id)
                continue;
            uint32 const r = Rank(c, id);
            if (!r || !Ready(c, r) || !BtPvp::DrAllows(e, r))
                continue;
            SpellInfo const* si = sSpellMgr->GetSpellInfo(r);
            if (!si)
                continue;
            if ((si->AuraInterruptFlags & AURA_INTERRUPT_FLAG_TAKE_DAMAGE) && BtPvp::HasDamageOverTime(e))
                continue;
            // self-centred AoE CC (Psychic Scream, Frost Nova, Intimidating Shout): only with the target in its radius
            bool selfAoe = false;
            for (SpellEffectInfo const& eff : si->GetEffects())
                if (eff.TargetA.GetTarget() == TARGET_SRC_CASTER && eff.IsAura())
                    selfAoe = true;
            if (selfAoe)
            {
                float rad = 8.0f;
                for (SpellEffectInfo const& eff : si->GetEffects())
                    if (eff.HasRadius())
                        rad = std::max(rad, eff.CalcRadius(c.bot));
                if (Dist(c.bot, e) > rad - 1.0f)
                    continue;
                if (Cast(c, c.bot, id, why, true))
                    return true;
                continue;
            }
            if (Cast(c, e, id, why))
                return true;
        }
        return false;
    }

    // team.opener_hold (owner 2026-11-27: "instead of charging, can my team stay behind the pillars so I can Sap the
    // team?"). Retail RMP / rogue openers: the team stays out of sight until the rogue opens. While a stealthed real
    // player of our team has not opened (stealthed, nobody of ours in combat, first 60 s of the hold): no advance -
    // seen by an enemy = step to the nearby spot no visible enemy sees (4 / 8 / 12 yd rings), else stand still.
    bool TeamOpenerHold(Ctx& c)
    {
        if (Pm(c, PRM_TEAM_OPENER_HOLD) < 0.5f || !c.bg || !c.bg->isArena() || c.bot->duel)
            return false;
        Player* bot = c.bot;
        BotState& s = *c.s;
        if (s.ohBg != c.bg->GetInstanceID())
        {
            s.ohBg = c.bg->GetInstanceID();
            s.ohStart = 0;
        }
        Player* lead = nullptr;
        for (Player* a : c.allies)
            if (a != bot && IsRealPlayer(a))
                lead = a;
        bool anyCombat = false;
        for (Player* a : c.allies)
            if (a->IsInCombat())
                anyCombat = true;
        if (!lead || !lead->HasStealthAura() || anyCombat || bot->IsInCombat())
        {
            if (anyCombat || bot->IsInCombat())
                s.ohStart = 1;  // opened: no hold again this match
            return false;
        }
        if (s.ohStart == 1)
            return false;
        // (owner 2026-11-27, rogue + Feral + Disc: "the druid should open with this comp") a stealthed teammate (Prowl,
        // Stealth) is not held: it walks in unseen and opens itself (Pounce) - only the visible ones wait
        if (bot->HasStealthAura())
            return false;
        // (owner 2026-11-27: "both stuck in the sewers" - Pure and Nature held 20 s in the Dalaran Sewers start pipe, z ~15
        // over the floor at 7) never hold up in the Dalaran pipes: come down first (the normal move / arena_unstuck)
        if (bot->GetMapId() == 617 && bot->GetPositionZ() > 11.0f)
            return false;
        if (!s.ohStart)
            s.ohStart = c.now | 2;
        if (c.now - s.ohStart > 60000)
            return false;
        // (owner 2026-11-27: "mages mostly use Invisibility at the beginning for a better position") A mage of the team
        // fades (66, 3 s, then 20 s invisible) at the start of the hold and follows the stealthed human ~10 yd behind;
        // its first action when he opens ends it. Movement does not break it.
        bool const invis = bot->HasAura(66) || bot->HasAura(32612);
        if (!invis && bot->getClass() == CLASS_MAGE && bot->HasSpell(66) && !bot->HasSpellCooldown(66) &&
            c.now - s.ohStart < 15000 && Cast(c, bot, 66, "invisibility (opener position)", true))
            return true;
        if (invis)
        {
            float const d = Dist(bot, lead);
            if (d > 12.0f)
            {
                float const a = lead->GetAngle(bot);
                float x = lead->GetPositionX() + std::cos(a) * 9.0f, y = lead->GetPositionY() + std::sin(a) * 9.0f, z;
                if (PointOk(bot, x, y, z))
                {
                    MoveTo(c, x, y, z, "follow the rogue (invisible)");
                    return true;
                }
            }
            if (s.moving && d <= 10.0f)
                StopMove(c);
            Act(c, "invisible, waiting for the opener");
            return true;
        }
        auto seenAt = [&](float x, float y, float z) {
            int n = 0;
            for (Player* e : c.enemies)
                if (e->GetExactDist(x, y, z) < 60.0f && LosFromPoint(e, x, y, z))
                    ++n;
            return n;
        };
        // (owner 2026-11-27, Ruins of Lordaeron: "they just waited in the small room, a death sentence for casters - they
        // should still move, just not start the fight before me") More than 22 yd behind the human: move up to ~18 yd
        // behind him, to the spot around that point the fewest visible enemies see.
        if (Dist(bot, lead) > 22.0f)
        {
            float const a = lead->GetAngle(bot);
            float const ax = lead->GetPositionX() + std::cos(a) * 18.0f, ay = lead->GetPositionY() + std::sin(a) * 18.0f;
            float px = 0, py = 0, pz = 0;
            int pn = 1 << 20;
            for (float r : {0.0f, 4.0f, 8.0f})
                for (int k = 0; k < (r > 0.0f ? 12 : 1); ++k)
                {
                    float const t = float(k) * float(M_PI) / 6.0f;
                    float x = ax + std::cos(t) * r, y = ay + std::sin(t) * r, z;
                    if (!PointOk(bot, x, y, z))
                        continue;
                    int const n = seenAt(x, y, z);
                    if (n < pn)
                    {
                        pn = n;
                        px = x;
                        py = y;
                        pz = z;
                    }
                }
            if (pn < (1 << 20))
            {
                MoveTo(c, px, py, pz, "move up behind the rogue (opener hold)");
                return true;
            }
        }
        int const now = seenAt(bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ());
        if (now == 0)
        {
            if (s.moving)
                StopMove(c);
            Act(c, "hold out of sight (opener)");
            return true;
        }
        float bx = 0, by = 0, bz = 0, bd = 1e9f;
        int bn = now;
        for (float r : {4.0f, 8.0f, 12.0f})
            for (int k = 0; k < 12; ++k)
            {
                float const a = float(k) * float(M_PI) / 6.0f;
                float x = bot->GetPositionX() + std::cos(a) * r, y = bot->GetPositionY() + std::sin(a) * r, z;
                if (!PointOk(bot, x, y, z))
                    continue;
                int const n = seenAt(x, y, z);
                if (n < bn || (n == bn && n < now && r < bd))
                {
                    bn = n;
                    bd = r;
                    bx = x;
                    by = y;
                    bz = z;
                }
            }
        if (bn < now)
        {
            MoveTo(c, bx, by, bz, "hide (opener hold)");
            return true;
        }
        if (s.moving)
            StopMove(c);
        Act(c, "hold (opener, no hiding spot)");
        return true;
    }

    bool TeamCalls(Ctx& c, Kit const* k)
    {
        if (!k || !c.bg || !c.bg->isArena() || (!c.callCc && !c.callPeel))
            return false;
        Player* bot = c.bot;
        BotState& s = *c.s;
        if (Controlled(bot) || bot->HasAuraType(SPELL_AURA_MOD_SILENCE))
            return false;
        auto usable = [&](Player* e) {
            return e && e->IsAlive() && std::find(c.enemies.begin(), c.enemies.end(), e) != c.enemies.end() &&
                   !Controlled(e) && !InBreakableCc(e) && !DamageImmune(e) && Dist(bot, e) <= 36.0f && Los(bot, e) &&
                   !(c.co->ccPending == e->GetGUID() && c.now - c.co->ccPendingMs < 2000);
        };
        if (c.callCc && c.callCc != s.callCcDone && c.now - c.callCc < CALL_MS)
        {
            for (Player* e : c.enemies)
                if (IsHealerP(e) && c.co->kill != e->GetGUID() && usable(e) && TeamCallCast(c, e, k, false, "call: cc the healer"))
                {
                    c.co->ccPending = e->GetGUID();
                    c.co->ccPendingMs = c.now;
                    s.callCcDone = c.callCc;
                    return true;
                }
        }
        if (c.callPeel && c.callPeel != s.callPeelDone && c.now - c.callPeel < CALL_MS)
        {
            Player* master = c.ai ? c.ai->GetMaster() : nullptr;
            for (Player* ward : {c.healer, master})
            {
                if (!ward || !ward->IsAlive())
                    continue;
                Player* best = nullptr;
                for (Player* e : c.enemies)
                    if ((e->GetVictim() == ward || e->GetTarget() == ward->GetGUID()) && Dist(e, ward) < (IsMeleeP(e) ? 8.0f : 40.0f) &&
                        usable(e) && (!best || (IsMeleeP(e) && !IsMeleeP(best)) || Dist(e, ward) < Dist(best, ward)))
                        best = e;
                if (best && TeamCallCast(c, best, k, true, ward == c.healer ? "call: peel our healer" : "call: peel the master"))
                {
                    c.co->ccPending = best->GetGUID();
                    c.co->ccPendingMs = c.now;
                    s.callPeelDone = c.callPeel;
                    return true;
                }
            }
        }
        return false;
    }
}  // namespace BrainImpl
