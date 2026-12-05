/*
 * mod-bot-tactics - arena bans (owner 2026-11-24: "bots using bombs in arena, I'm pretty sure they were banned").
 * Original 3.3.5 allowed engineering explosives in arena (trade goods, no arena flag); WotLK Classic removed them.
 * The owner wants the Classic rule: in an arena match nobody (players or bots) can use
 *   - any item of class Trade Goods / subclass Explosives (Cobalt Frag Bomb, Saronite Bomb, Global Thermal Sapper
 *     Charge, Explosive Decoy, older grenades / bombs),
 *   - the Frag Belt tinker (67890, cast from the belt) and anything listed in BotTactics.ArenaBan.Spells.
 * Engineering gloves (Hyperspeed, Pyro Rocket) and Nitro Boosts stay allowed. Checked at spell prepare (any caster,
 * any code path: the client item-use handler and the bots' direct casts). Config: BotTactics.ArenaBan.Enable (1),
 * BotTactics.ArenaBan.Spells ("67890").
 */

#include "Config.h"
#include "Item.h"
#include "ItemTemplate.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "Spell.h"
#include "SpellInfo.h"
#include <sstream>
#include <string>
#include <unordered_set>

namespace
{
    bool g_banEnable = true;
    std::unordered_set<uint32> g_banSpells;

    void LoadArenaBans()
    {
        g_banEnable = sConfigMgr->GetOption<bool>("BotTactics.ArenaBan.Enable", false);
        g_banSpells.clear();
        std::stringstream ss(sConfigMgr->GetOption<std::string>("BotTactics.ArenaBan.Spells", "67890"));
        std::string tok;
        while (std::getline(ss, tok, ','))
            if (uint32 id = uint32(std::strtoul(tok.c_str(), nullptr, 10)))
                g_banSpells.insert(id);
    }
}

class ArenaBansWorldScript : public WorldScript
{
public:
    ArenaBansWorldScript() : WorldScript("bot_tactics_arena_bans_world", { WORLDHOOK_ON_AFTER_CONFIG_LOAD }) {}

    void OnAfterConfigLoad(bool /*reload*/) override { LoadArenaBans(); }
};

class ArenaBansSpellScript : public AllSpellScript
{
public:
    ArenaBansSpellScript() : AllSpellScript("bot_tactics_arena_bans_spell", { ALLSPELLHOOK_CAN_PREPARE }) {}

    bool CanPrepare(Spell* spell, SpellCastTargets const* /*targets*/, AuraEffect const* /*triggeredByAura*/) override
    {
        if (!g_banEnable || !spell)
            return true;
        Player* caster = spell->GetCaster() ? spell->GetCaster()->ToPlayer() : nullptr;
        if (!caster || !caster->InArena())
            return true;
        if (g_banSpells.count(spell->GetSpellInfo()->Id))
            return false;
        if (Item* item = spell->m_CastItem)
            if (ItemTemplate const* proto = item->GetTemplate())
                if (proto->Class == ITEM_CLASS_TRADE_GOODS && proto->SubClass == ITEM_SUBCLASS_EXPLOSIVES)
                    return false;
        return true;
    }
};

void AddSC_bot_tactics_arena_bans()
{
    new ArenaBansWorldScript();
    new ArenaBansSpellScript();
}
