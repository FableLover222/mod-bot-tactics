/*
 * mod-bot-tactics - quest item drop rate (owner request 2026-11-08).
 *
 * The core only has drop rates per item QUALITY (Rate.Drop.Item.Normal etc.), and most quest items are white,
 * so raising "Normal" would also multiply every white trade good / junk drop. This multiplies only loot entries
 * flagged needs_quest (items that drop only while you have the quest), via the OnItemRoll hook.
 *
 *   BotTactics.QuestDropRate = 3     # 1 = stock; chance is capped at 100%
 */

#include "Config.h"
#include "LootMgr.h"
#include "Player.h"
#include "ScriptMgr.h"

#include <algorithm>

namespace
{
    float g_questDropRate = 1.0f;
}

class BotTacticsQuestDropConfig : public WorldScript
{
public:
    BotTacticsQuestDropConfig() : WorldScript("BotTacticsQuestDropConfig", {WORLDHOOK_ON_AFTER_CONFIG_LOAD}) {}

    void OnAfterConfigLoad(bool /*reload*/) override
    {
        g_questDropRate = std::max(0.0f, sConfigMgr->GetOption<float>("BotTactics.QuestDropRate", 1.0f));
    }
};

class BotTacticsQuestDropRoll : public GlobalScript
{
public:
    BotTacticsQuestDropRoll() : GlobalScript("BotTacticsQuestDropRoll", {GLOBALHOOK_ON_ITEM_ROLL}) {}

    bool OnItemRoll(Player const* /*player*/, LootStoreItem const* item, float& chance, Loot& /*loot*/,
                    LootStore const& /*store*/) override
    {
        if (item && item->needs_quest && g_questDropRate != 1.0f && chance < 100.0f)
            chance = std::min(100.0f, chance * g_questDropRate);
        return true;  // keep rolling normally
    }
};

void AddSC_bot_tactics_quest_drop()
{
    new BotTacticsQuestDropConfig();
    new BotTacticsQuestDropRoll();
}
