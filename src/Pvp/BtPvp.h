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
    };
    std::shared_ptr<SpellLists const> GetSpellLists();
    void SetSpellLists(std::shared_ptr<SpellLists const> lists);

    bool IsControlled(Unit* u);
    bool EnemyCanBreakStun(Unit* enemy);
    Unit* EnemyPlayerTarget(Player* bot);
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
    }

private:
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
    }

private:
    static Action* cc_healer(PlayerbotAI* ai) { return new BtCcHealerAction(ai); }
    static Action* stun_target(PlayerbotAI* ai) { return new BtStunTargetAction(ai); }
    static Action* escape_cc(PlayerbotAI* ai) { return new BtEscapeCcAction(ai); }
    static Action* break_cc(PlayerbotAI* ai) { return new BtBreakCcAction(ai); }
};

#endif
