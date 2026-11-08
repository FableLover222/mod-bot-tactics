/*
 * mod-bot-tactics - team crowd-control CHAINING for arena bots (part of the "bt pvp" strategy).
 *
 * Shared CC timeline, per arena (key: map id + instance id) and per enemy unit, mutex-protected because
 * arenas run on different map threads:
 *   - current CC on the unit: read live from its auras (longest hard CC / silence: remaining ms, DR group);
 *   - DR state per DR group: the core's own tracking (Unit::GetDiminishing, GetDiminishingReturnsGroupForSpell);
 *   - a claim {bot, spell, DR group, cast end, expected land, expected end}: written when a bot casts a chain
 *     CC so teammates see a CC that is still casting / in flight. Dropped when stale, when the claimer was
 *     interrupted, and with the whole arena when it ends (status WAIT_LEAVE) or is not touched for 60 s.
 *
 * Chain rule ("is it my turn?"): a castable CC X on enemy E is cast when E's current CC (aura or pending
 * claim) remains <= cast time(X) + projectile travel + BotTactics.Pvp.Chain.LeadMs, so the next CC lands just
 * as the previous one ends. DR: core level must still be full/half for X's group (same-group follow-ups
 * included, since the core level already counts the CC still running); a spell of a DIFFERENT DR group than
 * the current CC is preferred over one of the same group. Turtled / immune targets are skipped.
 *
 * Targets (arena): the team kill target ("arena kill target") gets the stun chain (BotTactics.Pvp.Chain.Stun.*)
 * once it is <= KillWindowPct HP or while it is already controlled; the off target (enemy healer, else the
 * other enemy) gets the CC chain (BotTactics.Pvp.Chain.Cc.*) while the kill target is <= HealerCcPct HP.
 *
 * War-bands (BtTeam.h): an engaged band's members share one timeline keyed "band:<id>" (top bit + band id);
 * the kill target is the band focus published by the coordinator, the off target team.ccTarget (prey healer while
 * he is not the focus, else the most dangerous prey member), CC'd only by the members the coordinator allows;
 * during the opener window, and on a healer focus, the stun (+ non-breakable silence) chain runs at any HP. Gated
 * by the band's own switch (BotTactics.Warband.Team.CcChain), not the arena Pvp.Chain.Enable.
 *
 * Damage discipline: "bt no damage on breakable cc" zeroes damage spells / melee whose target is in a
 * damage-breakable CC (Polymorph, Blind, Gouge, Sap, Repentance, Fear, Hex, Freezing Trap/Arrow, Scatter...),
 * AoE damage with such a target nearby; "bt target in cc" -> "bt leave cc target" moves the bot (and its pet)
 * onto the kill target, or stops attacking when nothing else is valid.
 */

#ifndef MOD_BOT_TACTICS_CC_CHAIN_H
#define MOD_BOT_TACTICS_CC_CHAIN_H

#include "Action.h"
#include "Multiplier.h"
#include "Trigger.h"

#include <string>
#include <vector>

class Player;
class Unit;
class PlayerbotAI;

namespace BtPvp
{
    struct SpellLists;
}

namespace BtCcChain
{
    struct Decision
    {
        Unit* target = nullptr;
        char const* spell = nullptr;  // points into the SpellLists snapshot the caller holds
        uint32 spellId = 0;
        bool offTarget = false;       // healer / off-target CC (else kill-target stun)
        // what was on the target when deciding (for the claim estimate and the debug line)
        int32 prevRemainingMs = 0;
        uint32 prevSpellId = 0;
        uint8 prevGroup = 0;
        bool prevPending = false;     // the "current CC" is a teammate's claim still casting/in flight
        uint8 drLevel = 0;            // core DIMINISHING_LEVEL_* the new CC will get
        uint32 castMs = 0;
        uint32 travelMs = 0;
    };

    // Timed pick of the first suitable spell of 'list' on 'target' (keepOut: unit an AoE must not catch).
    bool Pick(PlayerbotAI* ai, Player* bot, Unit* target, std::vector<std::string> const& list, Unit* keepOut,
              bool offTarget, Decision& out);
    // Arena decision: kill-target stun chain or off-target CC chain, whichever is due first.
    bool DecideArena(PlayerbotAI* ai, Player* bot, BtPvp::SpellLists const& lists, Decision& out);
    // Arena (above) or engaged war-band member (band focus = kill target, prey healer = off target).
    bool Decide(PlayerbotAI* ai, Player* bot, BtPvp::SpellLists const& lists, Decision& out);
    // Cast + claim + debug line. 'tag' names the caller in the log.
    bool Cast(PlayerbotAI* ai, Player* bot, Decision const& d, char const* tag);

    bool UnderBreakableCc(Unit* u);  // an aura that damage removes (or a fear) and that controls the unit
    // Chain on for this bot: arena -> BotTactics.Pvp.Chain.Enable; engaged war-band member -> the band plan (Team.CcChain).
    bool ChainOn(Player* bot);
}

class BtCcChainTrigger : public Trigger
{
public:
    BtCcChainTrigger(PlayerbotAI* ai) : Trigger(ai, "bt cc chain", 1) {}
    bool IsActive() override;
};

class BtTargetInCcTrigger : public Trigger
{
public:
    BtTargetInCcTrigger(PlayerbotAI* ai) : Trigger(ai, "bt target in cc", 1) {}
    bool IsActive() override;
};

class BtChainCcAction : public Action
{
public:
    BtChainCcAction(PlayerbotAI* ai) : Action(ai, "bt chain cc") {}
    bool Execute(Event event) override;
};

class BtLeaveCcTargetAction : public Action
{
public:
    BtLeaveCcTargetAction(PlayerbotAI* ai) : Action(ai, "bt leave cc target") {}
    bool Execute(Event event) override;
};

class BtNoDamageOnBreakableCcMultiplier : public Multiplier
{
public:
    BtNoDamageOnBreakableCcMultiplier(PlayerbotAI* ai) : Multiplier(ai, "bt no damage on breakable cc") {}
    float GetValue(Action* action) override;
};

#endif
