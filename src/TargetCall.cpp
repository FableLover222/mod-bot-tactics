/*
 * mod-bot-tactics - target call (owner 2026-11-24): "Blue or any other DPS should tell me what target he's going for;
 * sometimes we don't target the same one, we waste time and lose."
 *
 * In arenas and battlegrounds, for every real player's group: a DPS bot of the group that settles on a new enemy player
 * (its victim, unchanged for SettleMs) says it in party chat ("-> Jocalia (Rogue)") and the first DPS bot of the group
 * puts the skull raid marker on its target (arenas only; in battlegrounds only the bots of our party near us call).
 * One call per switch; at most one call per bot every 3 s.
 * Runs on WorldScript::OnUpdate (never concurrent with map updates), every 500 ms, only for real players' groups.
 * Config: BotTactics.TargetCall.Enable (default 1), BotTactics.TargetCall.SettleMs (default 800).
 */

#include "Config.h"
#include "Group.h"
#include "Map.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "Playerbots.h"
#include "ScriptMgr.h"
#include "SharedDefines.h"
#include "Timer.h"
#include <unordered_map>

namespace
{
    constexpr uint8 ICON_SKULL = 7;

    struct CallState
    {
        ObjectGuid seen;       // victim seen last tick
        uint32 seenSinceMs = 0;
        ObjectGuid called;     // victim last announced
        uint32 lastCallMs = 0;
    };
    std::unordered_map<ObjectGuid, CallState> g_calls;  // bot -> state (world thread only)

    char const* ClassName(uint8 cls)
    {
        switch (cls)
        {
            case CLASS_WARRIOR: return "Warrior";
            case CLASS_PALADIN: return "Paladin";
            case CLASS_HUNTER: return "Hunter";
            case CLASS_ROGUE: return "Rogue";
            case CLASS_PRIEST: return "Priest";
            case CLASS_DEATH_KNIGHT: return "Death Knight";
            case CLASS_SHAMAN: return "Shaman";
            case CLASS_MAGE: return "Mage";
            case CLASS_WARLOCK: return "Warlock";
            case CLASS_DRUID: return "Druid";
            default: return "?";
        }
    }
}

class TargetCallWorldScript : public WorldScript
{
public:
    TargetCallWorldScript() : WorldScript("bot_tactics_target_call", { WORLDHOOK_ON_UPDATE }) {}

    void OnUpdate(uint32 diff) override
    {
        _tick += diff;
        if (_tick < 500)
            return;
        uint32 const step = _tick;
        _tick = 0;
        if (!sConfigMgr->GetOption<bool>("BotTactics.TargetCall.Enable", true))
            return;
        uint32 const settleMs = sConfigMgr->GetOption<uint32>("BotTactics.TargetCall.SettleMs", 800);
        uint32 const now = getMSTime();

        for (auto const& [guid, real] : ObjectAccessor::GetPlayers())
        {
            if (!real || !real->IsInWorld() || GET_PLAYERBOT_AI(real) || !real->InBattleground())
                continue;
            Group* group = real->GetGroup();
            if (!group)
                continue;

            bool skullDone = false;
            for (GroupReference* ref = group->GetFirstMember(); ref; ref = ref->next())
            {
                Player* bot = ref->GetSource();
                if (!bot || bot == real || !bot->IsInWorld() || !bot->IsAlive() || !GET_PLAYERBOT_AI(bot) ||
                    bot->GetMap() != real->GetMap() || !PlayerbotAI::IsDps(bot, true))
                    continue;
                // Battlegrounds: only the bots of our own party, near us (a 15-man raid of callers would be spam).
                bool const arena = real->InArena();
                if (!arena && (!group->SameSubGroup(real->GetGUID(), bot->GetGUID()) || real->GetDistance(bot) > 60.0f))
                    continue;

                // GetVictim is the melee/auto-attack target; a caster that only casts may have none: use its selection.
                Unit* victim = bot->GetVictim();
                if (!victim)
                    victim = ObjectAccessor::GetUnit(*bot, bot->GetTarget());
                Player* target = victim ? victim->ToPlayer() : nullptr;
                CallState& st = g_calls[bot->GetGUID()];
                if (!target || !target->IsAlive() || !bot->IsHostileTo(target))
                {
                    st.seen.Clear();
                    st.seenSinceMs = 0;
                    continue;
                }
                if (st.seen != target->GetGUID())
                {
                    st.seen = target->GetGUID();
                    st.seenSinceMs = 0;
                }
                else
                    st.seenSinceMs += step;

                bool const settled = st.seenSinceMs >= settleMs;
                if (settled && st.called != target->GetGUID() && getMSTimeDiff(st.lastCallMs, now) >= 3000)
                {
                    st.called = target->GetGUID();
                    st.lastCallMs = now;
                    std::string msg = std::string("-> ") + target->GetName() + " (" + ClassName(target->getClass()) + ")";
                    if (PlayerbotAI* ai = GET_PLAYERBOT_AI(bot))
                        ai->SayToParty(msg);
                }
                // The first DPS bot of the group owns the skull.
                if (arena && settled && !skullDone)
                {
                    skullDone = true;
                    if (group->GetTargetIcon(ICON_SKULL) != target->GetGUID())
                        group->SetTargetIcon(ICON_SKULL, bot->GetGUID(), target->GetGUID());
                }
                else if (arena && !skullDone)
                    skullDone = true;  // the first DPS bot is still settling: nobody else takes the skull meanwhile
            }
        }
    }

private:
    uint32 _tick = 0;
};

void AddSC_bot_tactics_target_call()
{
    new TargetCallWorldScript();
}
