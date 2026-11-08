/*
 * mod-bot-tactics - PvP layer ("bt pvp" combat strategy) for mod-playerbots bots.
 *
 * While active, the stock "every man for himself" / "will of the forsaken" reactions (instant on any loss of
 * control, racials strategy) are zeroed by a multiplier so only "bt break cc" decides when to break.
 *
 * Installed only while a bot is in a PvP fight (duel, battleground/arena, or fighting an enemy
 * player) by the gate in BotTacticsModule.cpp, so idle and PvE bots pay nothing.
 *
 *   bt kill window  -> bt stun target   : enemy player <= KillWindowPct HP, not already controlled,
 *                                          DR (core-tracked) still at full/half -> class stun.
 *   bt peel self    -> bt escape cc     : own HP <= PeelPct and an enemy player in melee on us (classes that
 *                                          can heal or kite only) ->
 *                                          class fear/incapacitate/root to buy time.
 *   bt kill window skips a stun while the enemy can instantly break it (medallion / Every Man for Himself)
 *                                          unless BotTactics.Pvp.StunIntoBreak = 1.
 *   bt cc break     -> bt break cc      : we are stunned/feared/charmed/polymorphed and it matters
 *                                          (HP <= TrinketPct or the enemy is low) -> PvP medallion,
 *                                          else racial (Every Man for Himself / Will of the Forsaken).
 *   bt healer cc window -> bt cc healer : arena only, non-healer bot: the team kill target ("arena kill target")
 *                                          is <= HealerCcPct HP and is not the enemy healer -> cast the first
 *                                          usable spell of BotTactics.Pvp.HealerCc.<Class> on the nearest enemy
 *                                          healer (in range + LoS, DR at full/half, not already CC'd/silenced/
 *                                          turtled, not claimed by a teammate's cast in the last 2 s). The bot's
 *                                          victim/selection stay on the kill target.
 *
 *   bt cc chain     -> bt chain cc      : arena team CC chaining (BtCcChain.h); with Chain.Enable it replaces
 *                                          the healer cc window and the arena kill-window stun, and times the
 *                                          duel/BG kill-window stun against CC already on the target.
 *   bt target in cc -> bt leave cc target : victim in a damage-breakable CC -> kill target / stop attacking;
 *                                          multiplier "bt no damage on breakable cc" zeroes such damage.
 *   bt peel healer  -> bt peel healer   : war-band only (BtTeam.h): the member the coordinator picked as peeler
 *                                          casts the first usable BotTactics.Warband.Team.Peel.<Class> spell on
 *                                          the prey member attacking the band healer (victim unchanged).
 *   bt burst        -> bt burst         : war-band only: while the coordinator's burst window is open (focus locked down
 *                                          or out of his team's LoS) non-healers fire BotTactics.Warband.Team.Burst.*.
 *   War-bands also use the CC chain / kill-window / off-target CC logic with the band focus as kill target; their
 *   switches are the band's own (Warband.UseBtPvp, Warband.Team.CcChain / HealerCc / OffTargetCc), never
 *   BotTactics.Pvp.Enable or the arena Pvp.Chain / HealerCc enables.
 *
 * Per-class spell lists (BotTactics.Pvp.Stun.<Class> / BotTactics.Pvp.Escape.<Class>) and the per-behaviour
 * switches (BotTactics.Pvp.KillWindow/Peel/CcBreak.Enable) come from the config, live with .reload config.
 */

#ifndef MOD_BOT_TACTICS_PVP_H
#define MOD_BOT_TACTICS_PVP_H

#include "Action.h"
#include "Multiplier.h"
#include "NamedObjectContext.h"
#include "Strategy.h"
#include "Trigger.h"

#include <array>
#include <cstddef>
#include <memory>
#include <string>
#include <vector>

class Player;
class SpellInfo;
class Unit;

namespace BtPvp
{
    struct Settings
    {
        float killWindowPct = 45.0f;
        float peelPct = 35.0f;
        float trinketPct = 60.0f;
        bool debug = false;
        bool killWindowEnable = true;
        bool peelEnable = true;
        bool ccBreakEnable = true;
        bool stunIntoBreak = false;  // true: kill-window stun even if the enemy can break it at once
        bool healerCcEnable = true;  // arena: CC the enemy healer while the team bursts the kill target
        float healerCcPct = 60.0f;   // ... once the kill target is at or below this HP%
        bool chainEnable = true;     // team CC chaining (BtCcChain.h); also times the kill-window stun
        uint32 chainLeadMs = 300;    // the next CC may land this much before the current one ends
    };
    Settings& Get();

    // Per-class spell names (as playerbots knows them), indexed by class id (CLASS_WARRIOR .. CLASS_DRUID).
    // Immutable once published: readers take a shared_ptr copy and hold it while they use the strings;
    // .reload config publishes a new snapshot and the old one dies with its last reader.
    constexpr std::size_t CLASS_SLOTS = 12;  // == MAX_CLASSES
    struct SpellLists
    {
        std::array<std::vector<std::string>, CLASS_SLOTS> stun;
        std::array<std::vector<std::string>, CLASS_SLOTS> escape;
        std::array<std::vector<std::string>, CLASS_SLOTS> healerCc;
        // Kill-window stun allowed even into an available enemy break when the enemy is at or below this HP%
        // (0 = never). Bench v2/v3: mages gained from it, rogues lost.
        std::array<float, CLASS_SLOTS> stunIntoBreakBelowPct{};
        // CC chain (BotTactics.Pvp.Chain.Stun/Cc.<Class>): stuns for the kill target, CC for the off target.
        std::array<std::vector<std::string>, CLASS_SLOTS> chainStun;
        std::array<std::vector<std::string>, CLASS_SLOTS> chainCc;
        // War-band peel (BotTactics.Warband.Team.Peel.<Class>): stun/snare/fear on a prey member hitting our healer.
        std::array<std::vector<std::string>, CLASS_SLOTS> peel;
        // War-band burst sync (BotTactics.Warband.Team.Burst.<Class> + Burst.All): offensive cooldowns.
        std::array<std::vector<std::string>, CLASS_SLOTS> burst;
    };
    std::shared_ptr<SpellLists const> GetSpellLists();
    void SetSpellLists(std::shared_ptr<SpellLists const> lists);

    bool IsControlled(Unit* u);
    bool EnemyCanBreakStun(Unit* enemy);
    Unit* EnemyPlayerTarget(Player* bot);

    // Shared helpers (implemented in BtPvp.cpp, also used by BtCcChain.cpp).
    uint32 SpellIdOf(PlayerbotAI* ai, char const* name);
    bool DrAllows(Unit* target, uint32 spellId);  // next application at full or half duration
    bool IsCcSpell(SpellInfo const* info);
    bool BreaksOnDamage(SpellInfo const* info);
    bool HasDamageOverTime(Unit* u);
    // Range to 'target' plus AoE safety: never catch 'keepOut' (may be null) in the spell's area.
    bool GeometryOk(Player* bot, SpellInfo const* info, Unit* target, Unit* keepOut);
    bool TeammateCastingCcOn(Player* bot, Unit* target);  // arena/BG teammate (bot or human) casting a CC on it
    bool StunStartAllowed(Player* bot, Unit* target);     // trinket / Every Man for Himself rule of the kill window
}

class BtKillWindowTrigger : public Trigger
{
public:
    BtKillWindowTrigger(PlayerbotAI* ai) : Trigger(ai, "bt kill window", 1) {}
    bool IsActive() override;
};

class BtPeelSelfTrigger : public Trigger
{
public:
    BtPeelSelfTrigger(PlayerbotAI* ai) : Trigger(ai, "bt peel self", 1) {}
    bool IsActive() override;
};

class BtCcBreakTrigger : public Trigger
{
public:
    BtCcBreakTrigger(PlayerbotAI* ai) : Trigger(ai, "bt cc break", 1) {}
    bool IsActive() override;
};

class BtHealerCcWindowTrigger : public Trigger
{
public:
    BtHealerCcWindowTrigger(PlayerbotAI* ai) : Trigger(ai, "bt healer cc window", 1) {}
    bool IsActive() override;
};

class BtPeelHealerTrigger : public Trigger
{
public:
    BtPeelHealerTrigger(PlayerbotAI* ai) : Trigger(ai, "bt peel healer", 1) {}
    bool IsActive() override;
};

class BtBurstTrigger : public Trigger
{
public:
    BtBurstTrigger(PlayerbotAI* ai) : Trigger(ai, "bt burst", 1) {}
    bool IsActive() override;
};

class BtBurstAction : public Action
{
public:
    BtBurstAction(PlayerbotAI* ai) : Action(ai, "bt burst") {}
    bool Execute(Event event) override;
};

class BtPeelHealerAction : public Action
{
public:
    BtPeelHealerAction(PlayerbotAI* ai) : Action(ai, "bt peel healer") {}
    bool Execute(Event event) override;
};

class BtStunTargetAction : public Action
{
public:
    BtStunTargetAction(PlayerbotAI* ai) : Action(ai, "bt stun target") {}
    bool Execute(Event event) override;
    bool isUseful() override;  // only when a listed stun is actually castable (else the trigger wastes ticks)
};

class BtEscapeCcAction : public Action
{
public:
    BtEscapeCcAction(PlayerbotAI* ai) : Action(ai, "bt escape cc") {}
    bool Execute(Event event) override;
    bool isUseful() override;
};

class BtCcHealerAction : public Action
{
public:
    BtCcHealerAction(PlayerbotAI* ai) : Action(ai, "bt cc healer") {}
    bool Execute(Event event) override;
};

class BtBreakCcAction : public Action
{
public:
    BtBreakCcAction(PlayerbotAI* ai) : Action(ai, "bt break cc") {}
    bool Execute(Event event) override;
};

class BtSuppressStockBreakMultiplier : public Multiplier
{
public:
    BtSuppressStockBreakMultiplier(PlayerbotAI* ai) : Multiplier(ai, "bt suppress stock cc break") {}
    float GetValue(Action* action) override;
};

#include "BtCcChain.h"  // chain triggers/actions/multiplier registered below

class BtPvpStrategy : public Strategy
{
public:
    BtPvpStrategy(PlayerbotAI* ai) : Strategy(ai) {}
    std::string const getName() override { return "bt pvp"; }
    void InitTriggers(std::vector<TriggerNode*>& triggers) override;
    void InitMultipliers(std::vector<Multiplier*>& multipliers) override;
};

class BtStrategyContext : public NamedObjectContext<Strategy>
{
public:
    BtStrategyContext() : NamedObjectContext<Strategy>(false, false) { creators["bt pvp"] = &BtStrategyContext::pvp; }

private:
    static Strategy* pvp(PlayerbotAI* ai) { return new BtPvpStrategy(ai); }
};

class BtTriggerContext : public NamedObjectContext<Trigger>
{
public:
    BtTriggerContext()
    {
        creators["bt kill window"] = &BtTriggerContext::kill_window;
        creators["bt peel self"] = &BtTriggerContext::peel_self;
        creators["bt cc break"] = &BtTriggerContext::cc_break;
        creators["bt healer cc window"] = &BtTriggerContext::healer_cc_window;
        creators["bt cc chain"] = &BtTriggerContext::cc_chain;
        creators["bt target in cc"] = &BtTriggerContext::target_in_cc;
        creators["bt peel healer"] = &BtTriggerContext::peel_healer;
        creators["bt burst"] = &BtTriggerContext::burst;
    }

private:
    static Trigger* cc_chain(PlayerbotAI* ai) { return new BtCcChainTrigger(ai); }
    static Trigger* target_in_cc(PlayerbotAI* ai) { return new BtTargetInCcTrigger(ai); }
    static Trigger* peel_healer(PlayerbotAI* ai) { return new BtPeelHealerTrigger(ai); }
    static Trigger* burst(PlayerbotAI* ai) { return new BtBurstTrigger(ai); }
    static Trigger* healer_cc_window(PlayerbotAI* ai) { return new BtHealerCcWindowTrigger(ai); }
    static Trigger* kill_window(PlayerbotAI* ai) { return new BtKillWindowTrigger(ai); }
    static Trigger* peel_self(PlayerbotAI* ai) { return new BtPeelSelfTrigger(ai); }
    static Trigger* cc_break(PlayerbotAI* ai) { return new BtCcBreakTrigger(ai); }
};

class BtActionContext : public NamedObjectContext<Action>
{
public:
    BtActionContext()
    {
        creators["bt stun target"] = &BtActionContext::stun_target;
        creators["bt escape cc"] = &BtActionContext::escape_cc;
        creators["bt break cc"] = &BtActionContext::break_cc;
        creators["bt cc healer"] = &BtActionContext::cc_healer;
        creators["bt chain cc"] = &BtActionContext::chain_cc;
        creators["bt leave cc target"] = &BtActionContext::leave_cc_target;
        creators["bt peel healer"] = &BtActionContext::peel_healer;
        creators["bt burst"] = &BtActionContext::burst;
    }

private:
    static Action* chain_cc(PlayerbotAI* ai) { return new BtChainCcAction(ai); }
    static Action* leave_cc_target(PlayerbotAI* ai) { return new BtLeaveCcTargetAction(ai); }
    static Action* peel_healer(PlayerbotAI* ai) { return new BtPeelHealerAction(ai); }
    static Action* burst(PlayerbotAI* ai) { return new BtBurstAction(ai); }
    static Action* cc_healer(PlayerbotAI* ai) { return new BtCcHealerAction(ai); }
    static Action* stun_target(PlayerbotAI* ai) { return new BtStunTargetAction(ai); }
    static Action* escape_cc(PlayerbotAI* ai) { return new BtEscapeCcAction(ai); }
    static Action* break_cc(PlayerbotAI* ai) { return new BtBreakCcAction(ai); }
};

#endif
