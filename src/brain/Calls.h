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
