/*
 * mod-bot-tactics - raid glory (owner 2026-11-24): the raids are a "zerg with loot" (RaidEase), so the meta
 * achievements' mounts come from clearing the raid: when its last boss dies, every real player in the instance gets
 * the raid's Glory achievement for its size, and with it the mount.
 *   Kel'Thuzad   10: Glory of the Raider (2137)            -> Reins of the Black Proto-Drake (44164)
 *                25: Glory of the Raider (2138)            -> Reins of the Plagued Proto-Drake (44175)
 *   Yogg-Saron   10: Glory of the Ulduar Raider (2957)     -> Reins of the Rusted Proto-Drake (45802)
 *                25: Glory of the Ulduar Raider (2958)     -> Reins of the Ironbound Proto-Drake (45801)
 *   The Lich King 10: Glory of the Icecrown Raider (4602)  -> Bloodbathed Frostbrood Vanquisher (51954)
 *                 25: Glory of the Icecrown Raider (4603)  -> Icebound Frostbrood Vanquisher (51955)
 * Ulduar / ICC rewards come from achievement_reward (mailed by the core); the Naxxramas pair has no row there, so the
 * reins are mailed here. Bots are skipped. Runs on the boss's death (UnitScript::OnUnitDeath, also for the RaidEase
 * early kills of the Lich King). Config: BotTactics.RaidGlory.Enable (1).
 */

#include "AchievementMgr.h"
#include "Config.h"
#include "DBCStores.h"
#include "DatabaseEnv.h"
#include "Item.h"
#include "Log.h"
#include "Mail.h"
#include "Map.h"
#include "Player.h"
#include "Playerbots.h"
#include "ScriptMgr.h"

namespace
{
    struct Glory
    {
        uint32 boss;
        uint32 ach10, ach25;
        uint32 mail10, mail25;  // reins mailed here (0 = the core's achievement_reward does it)
    };

    Glory const GLORIES[] = {
        {15990, 2137, 2138, 44164, 44175},  // Kel'Thuzad
        {33288, 2957, 2958, 0, 0},          // Yogg-Saron
        {36597, 4602, 4603, 0, 0},          // The Lich King
    };

    void MailReins(Player* player, uint32 itemId, char const* what)
    {
        if (!itemId || player->HasItemCount(itemId, 1, true))
            return;
        if (Item* item = Item::CreateItem(itemId, 1, player))
        {
            CharacterDatabaseTransaction trans = CharacterDatabase.BeginTransaction();
            item->SaveToDB(trans);
            MailDraft(what, "For clearing the raid.")
                .AddItem(item)
                .SendMailTo(trans, MailReceiver(player),
                            MailSender(MAIL_NORMAL, player->GetGUID().GetCounter(), MAIL_STATIONERY_GM));
            CharacterDatabase.CommitTransaction(trans);
        }
    }
}

class RaidGloryUnitScript : public UnitScript
{
public:
    RaidGloryUnitScript() : UnitScript("bot_tactics_raid_glory", true, { UNITHOOK_ON_UNIT_DEATH }) {}

    void OnUnitDeath(Unit* unit, Unit* /*killer*/) override
    {
        if (!unit || !unit->IsCreature() || !sConfigMgr->GetOption<bool>("BotTactics.RaidGlory.Enable", false))
            return;
        Map* map = unit->GetMap();
        if (!map || !map->IsRaid())
            return;
        uint32 const entry = unit->GetEntry();
        for (Glory const& g : GLORIES)
        {
            if (g.boss != entry)
                continue;
            bool const big = map->Is25ManRaid();
            uint32 const achId = big ? g.ach25 : g.ach10;
            AchievementEntry const* ach = sAchievementStore.LookupEntry(achId);
            if (!ach)
                return;
            for (auto const& ref : map->GetPlayers())
            {
                Player* p = ref.GetSource();
                if (!p || (GET_PLAYERBOT_AI(p) && !IsSelfBot(p)) || p->HasAchieved(achId))
                    continue;
                p->CompletedAchievement(ach);
                MailReins(p, big ? g.mail25 : g.mail10, ach->name[0] ? ach->name[0] : "Glory");
                LOG_INFO("module", "[RaidGlory] {}: achievement {} ({}-man) for killing {}", p->GetName(), achId,
                         big ? 25 : 10, unit->GetName());
            }
            return;
        }
    }
};

void AddSC_bot_tactics_raid_glory()
{
    new RaidGloryUnitScript();
}
