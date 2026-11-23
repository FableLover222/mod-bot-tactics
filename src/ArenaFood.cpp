/*
 * mod-bot-tactics - arena food (owner 2026-11-24): "instead of the trading, just add food to the inventory at the
 * beginning of the arena". Every player entering an arena gets his conjured mana food topped up to one stack of 20:
 * Conjured Mana Strudel (level 80) or Conjured Mana Pie (level 74-79). Conjured items vanish on their own later.
 * Config: BotTactics.ArenaFood.Enable (default 1).
 */

#include "Config.h"
#include "Map.h"
#include "Player.h"
#include "ScriptMgr.h"

namespace
{
    constexpr uint32 ITEM_MANA_STRUDEL = 43523;  // level 80
    constexpr uint32 ITEM_MANA_PIE = 43518;      // level 74
    constexpr uint32 STACK = 20;
}

class ArenaFoodPlayerScript : public PlayerScript
{
public:
    ArenaFoodPlayerScript() : PlayerScript("bot_tactics_arena_food", { PLAYERHOOK_ON_MAP_CHANGED }) {}

    void OnPlayerMapChanged(Player* player) override
    {
        if (!player || !sConfigMgr->GetOption<bool>("BotTactics.ArenaFood.Enable", true))
            return;
        Map* map = player->GetMap();
        if (!map || !map->IsBattleArena() || player->GetLevel() < 74)
            return;
        uint32 const item = player->GetLevel() >= 80 ? ITEM_MANA_STRUDEL : ITEM_MANA_PIE;
        uint32 const have = player->GetItemCount(item, false);
        if (have < STACK)
            player->AddItem(item, STACK - have);
    }
};

void AddSC_bot_tactics_arena_food()
{
    new ArenaFoodPlayerScript();
}
