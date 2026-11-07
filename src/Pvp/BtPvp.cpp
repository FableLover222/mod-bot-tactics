/*
 * mod-bot-tactics - PvP layer implementation. See BtPvp.h for the behaviour summary.
 */

#include "BtPvp.h"

#include "Event.h"
#include "Item.h"
#include "ItemTemplate.h"
#include "Opcodes.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "Playerbots.h"
#include "SharedDefines.h"
#include "SpellAuraDefines.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "Unit.h"
#include "WorldPacket.h"
#include "WorldSession.h"
#include "Log.h"

#include <vector>

namespace
{
    constexpr uint32 SPELL_PVP_TRINKET = 42292;
    constexpr uint32 SPELL_EVERY_MAN_FOR_HIMSELF = 59752;
    constexpr uint32 SPELL_WILL_OF_THE_FORSAKEN = 7744;

    // Static tables: returning std::initializer_list from a function dangles (its array dies with the call).
    using Names = std::vector<char const*>;

    // Offensive control for a kill window (target low): stuns first.
    Names const& StunList(uint8 cls)
    {
        static Names const warrior{"concussion blow", "shockwave"}, paladin{"hammer of justice"},
            rogue{"cheap shot"}, priest{"psychic horror"}, mage{"deep freeze"}, warlock{"shadowfury"},
            hunter{"intimidation"}, druid{"bash", "maim"}, none{};
        switch (cls)
        {
            case CLASS_WARRIOR: return warrior;
            case CLASS_PALADIN: return paladin;
            case CLASS_ROGUE: return rogue;
            case CLASS_PRIEST: return priest;
            case CLASS_MAGE: return mage;
            case CLASS_WARLOCK: return warlock;
            case CLASS_HUNTER: return hunter;
            case CLASS_DRUID: return druid;
            default: return none;
        }
    }

    // Self-peel when we are low and an enemy player is on us: fear / incapacitate / root.
    Names const& EscapeList(uint8 cls)
    {
        // Only classes that can use the bought time (heal or kite). Bench v2: warrior/rogue peel did not pay.
        static Names const warrior{}, paladin{"hammer of justice", "repentance"},
            rogue{}, priest{"psychic scream"}, dk{}, shaman{"hex", "frost shock"},
            mage{"frost nova", "polymorph"}, warlock{"howl of terror", "death coil", "fear"}, hunter{"scatter shot"},
            druid{"cyclone", "entangling roots"}, none{};
        switch (cls)
        {
            case CLASS_WARRIOR: return warrior;
            case CLASS_PALADIN: return paladin;
            case CLASS_ROGUE: return rogue;
            case CLASS_PRIEST: return priest;
            case CLASS_DEATH_KNIGHT: return dk;
            case CLASS_SHAMAN: return shaman;
            case CLASS_MAGE: return mage;
            case CLASS_WARLOCK: return warlock;
            case CLASS_HUNTER: return hunter;
            case CLASS_DRUID: return druid;
            default: return none;
        }
    }

    constexpr uint64 CONTROL_MECHANICS = (1ULL << MECHANIC_POLYMORPH) | (1ULL << MECHANIC_SAPPED) |
                                         (1ULL << MECHANIC_SLEEP) | (1ULL << MECHANIC_HORROR) |
                                         (1ULL << MECHANIC_KNOCKOUT) | (1ULL << MECHANIC_DISORIENTED) |
                                         (1ULL << MECHANIC_BANISH) | (1ULL << MECHANIC_FREEZE);

    uint32 SpellIdOf(PlayerbotAI* ai, char const* name)
    {
        return ai->GetAiObjectContext()->GetValue<uint32>("spell id", name)->Get();
    }

    // Core-tracked diminishing returns: allow full and half duration, skip quarter and immune.
    bool DrAllows(Unit* target, uint32 spellId)
    {
        SpellInfo const* info = sSpellMgr->GetSpellInfo(spellId);
        if (!info)
            return false;
        DiminishingGroup group = GetDiminishingReturnsGroupForSpell(info, false);
        if (group == DIMINISHING_NONE)
            return true;
        return target->GetDiminishing(group) <= DIMINISHING_LEVEL_2;
    }

    char const* PickSpell(PlayerbotAI* ai, Names const& list, Unit* target)
    {
        for (char const* name : list)
        {
            uint32 id = SpellIdOf(ai, name);
            bool can = id && ai->CanCastSpell(name, target);
            bool dr = id && DrAllows(target, id);
            if (BtPvp::Get().debug)
            {
                Player* b = ai->GetBot();
                LOG_INFO("module", "[BT]   {} '{}': id={} known={} cd={} canCast={} drOk={} dist={:.1f}", b->GetName(),
                         name, id, id ? b->HasSpell(id) : false, id ? b->HasSpellCooldown(id) : false, can, dr,
                         b->GetDistance(target));
            }
            if (can && dr)
                return name;
        }
        return nullptr;
    }

    Item* FindPvpTrinket(Player* bot)
    {
        if (bot->HasSpellCooldown(SPELL_PVP_TRINKET))
            return nullptr;
        for (uint8 slot : {EQUIPMENT_SLOT_TRINKET1, EQUIPMENT_SLOT_TRINKET2})
        {
            Item* item = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
            if (!item)
                continue;
            for (uint8 i = 0; i < MAX_ITEM_PROTO_SPELLS; ++i)
            {
                _Spell const& s = item->GetTemplate()->Spells[i];
                if (s.SpellId == int32(SPELL_PVP_TRINKET) && s.SpellTrigger == ITEM_SPELLTRIGGER_ON_USE)
                    return item;
            }
        }
        return nullptr;
    }

    bool FearLike(Player* bot)
    {
        return bot->HasAuraType(SPELL_AURA_MOD_FEAR) || bot->HasAuraType(SPELL_AURA_MOD_CHARM) ||
               bot->HasAuraWithMechanic(1ULL << MECHANIC_SLEEP);
    }

    uint32 RacialBreak(Player* bot)
    {
        if (bot->HasSpell(SPELL_EVERY_MAN_FOR_HIMSELF) && !bot->HasSpellCooldown(SPELL_EVERY_MAN_FOR_HIMSELF))
            return SPELL_EVERY_MAN_FOR_HIMSELF;
        if (FearLike(bot) && bot->HasSpell(SPELL_WILL_OF_THE_FORSAKEN) &&
            !bot->HasSpellCooldown(SPELL_WILL_OF_THE_FORSAKEN))
            return SPELL_WILL_OF_THE_FORSAKEN;
        return 0;
    }
}

namespace BtPvp
{
    Settings& Get()
    {
        static Settings s;
        return s;
    }

    bool IsControlled(Unit* u)
    {
        return u->HasAuraType(SPELL_AURA_MOD_STUN) || u->HasAuraType(SPELL_AURA_MOD_FEAR) ||
               u->HasAuraType(SPELL_AURA_MOD_CONFUSE) || u->HasAuraType(SPELL_AURA_MOD_CHARM) ||
               u->HasAuraWithMechanic(CONTROL_MECHANICS);
    }

    // Medallion (42292) or Every Man for Himself (59752) ready: a stun would be broken at once.
    bool EnemyCanBreakStun(Unit* enemy)
    {
        Player* p = enemy->ToPlayer();
        if (!p)
            return false;
        if (FindPvpTrinket(p))
            return true;
        return p->HasSpell(SPELL_EVERY_MAN_FOR_HIMSELF) && !p->HasSpellCooldown(SPELL_EVERY_MAN_FOR_HIMSELF);
    }

    Unit* EnemyPlayerTarget(Player* bot)
    {
        Unit* t = bot->GetVictim();
        if (!t || !t->IsPlayer() || !t->IsAlive() || !bot->IsValidAttackTarget(t))
            return nullptr;
        return t;
    }
}

bool BtKillWindowTrigger::IsActive()
{
    Unit* t = BtPvp::EnemyPlayerTarget(bot);
    if (!t || t->GetHealthPct() > BtPvp::Get().killWindowPct || BtPvp::IsControlled(t))
        return false;
    // Never feed a stun into an instant break (bench v2: rogues/paladins lost damage doing it).
    return !BtPvp::EnemyCanBreakStun(t);
}

bool BtPeelSelfTrigger::IsActive()
{
    if (bot->GetHealthPct() > BtPvp::Get().peelPct)
        return false;
    Unit* t = BtPvp::EnemyPlayerTarget(bot);
    return t && t->GetVictim() == bot && bot->IsWithinMeleeRange(t) && !BtPvp::IsControlled(t);
}

bool BtCcBreakTrigger::IsActive()
{
    if (!BtPvp::IsControlled(bot))
        return false;
    if (bot->GetHealthPct() <= BtPvp::Get().trinketPct)
        return true;
    Unit* t = BtPvp::EnemyPlayerTarget(bot);
    return t && t->GetHealthPct() <= 25.0f;
}

bool BtStunTargetAction::Execute(Event /*event*/)
{
    Unit* t = BtPvp::EnemyPlayerTarget(bot);
    if (!t)
        return false;
    char const* name = PickSpell(botAI, StunList(bot->getClass()), t);
    bool ok = name && botAI->CastSpell(name, t);
    if (BtPvp::Get().debug)
        LOG_INFO("module", "[BT] {} stun on {} ({:.0f}%): {} -> {}", bot->GetName(), t->GetName(), t->GetHealthPct(),
                 name ? name : "none castable", ok ? "cast" : "failed");
    return ok;
}

bool BtEscapeCcAction::Execute(Event /*event*/)
{
    Unit* t = BtPvp::EnemyPlayerTarget(bot);
    if (!t)
        return false;
    char const* name = PickSpell(botAI, EscapeList(bot->getClass()), t);
    bool ok = name && botAI->CastSpell(name, t);
    if (BtPvp::Get().debug)
        LOG_INFO("module", "[BT] {} peel vs {} (own {:.0f}%): {} -> {}", bot->GetName(), t->GetName(),
                 bot->GetHealthPct(), name ? name : "none castable", ok ? "cast" : "failed");
    return ok;
}

bool BtBreakCcAction::Execute(Event /*event*/)
{
    if (Item* item = FindPvpTrinket(bot))
    {
        // Same path as a real client click (CMSG_USE_ITEM): the core honours the medallion's
        // usable-while-controlled attributes there; CanCastSpell refuses under LOST_CONTROL.
        uint8 bagIndex = item->GetBagSlot();
        uint8 slot = item->GetSlot();
        uint8 castCount = 1;
        ObjectGuid itemGuid = item->GetGUID();
        uint32 glyphIndex = 0;
        uint8 castFlags = 0;
        uint32 targetFlag = TARGET_FLAG_NONE;

        WorldPacket packet(CMSG_USE_ITEM);
        packet << bagIndex << slot << castCount << SPELL_PVP_TRINKET << itemGuid << glyphIndex << castFlags;
        packet << targetFlag << bot->GetPackGUID();
        bot->GetSession()->HandleUseItemOpcode(packet);
        return true;
    }
    if (uint32 racial = RacialBreak(bot))
        return bot->CastSpell(bot, racial, false) == SPELL_CAST_OK;
    return false;
}

float BtSuppressStockBreakMultiplier::GetValue(Action* action)
{
    std::string const& name = action->getName();
    return (name == "every man for himself" || name == "will of the forsaken") ? 0.0f : 1.0f;
}

void BtPvpStrategy::InitMultipliers(std::vector<Multiplier*>& multipliers)
{
    multipliers.push_back(new BtSuppressStockBreakMultiplier(botAI));
}

void BtPvpStrategy::InitTriggers(std::vector<TriggerNode*>& triggers)
{
    triggers.push_back(new TriggerNode("bt cc break", {NextAction("bt break cc", ACTION_EMERGENCY + 2)}));
    triggers.push_back(new TriggerNode("bt peel self", {NextAction("bt escape cc", ACTION_EMERGENCY - 5)}));
    triggers.push_back(new TriggerNode("bt kill window", {NextAction("bt stun target", ACTION_INTERRUPT + 2)}));
}
