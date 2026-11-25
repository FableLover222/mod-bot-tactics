/*
 * mod-bot-tactics - battleground re-gear of random bots to their item-level band.
 *
 * Every random bot has a fixed gear ceiling (PlayerbotFactory::RandomBotItemLevelCap: its band of
 * Playerbots.RandomGearItemLevelBands, picked by guid hash, clamped by RandomGearScoreLimit / GearMaxItemLevel), but a
 * level-80 bot only re-rolls its gear on randomize (hours to days). After a band change (phase 3: 200..245) the
 * battleground population would wear the old ceiling for a long time. So: when a random max-level bot enters a
 * battleground (not an arena) and the average item level of its equipped gear is more than
 * BotTactics.PvpLoadout.BgRegearBelow (12) under its band ceiling, or above the ceiling, it is re-geared once to the
 * band: strip + roll with the random-bot settings (the same AutoGear call war-band empowerment uses), enchants and gems
 * included. It then scores for its PvP talents (PvpLoadout switches the talent group synchronously at entry).
 *
 * Skipped: arenas, pinned bots (arena ladder pool, benches), bench / gate overrides, war-band members (their raised
 * ceiling is the point), alt / addclass bots. A bot is looked at once per BotTactics.PvpLoadout.BgRegearHours (12)
 * whatever the outcome (in memory, not persisted: after a restart one more check per bot).
 *
 * Threads: the entry hook runs on the entering bot's map thread and only queues the guid (mutex). The world tick
 * (between map updates) does the work, one bot per tick, only alive and out of combat (else retried for 120 s).
 * No DB access; the factory's item caches are built at startup.
 *
 * Keys: BotTactics.PvpLoadout.BgRegear (1), BgRegearBelow (12), BgRegearHours (12), BgRegearLog (1).
 * Command: .bt bgregear status
 */
#include "BotTactics.h"
#include "PvpLoadout.h"

#include "Battleground.h"
#include "Chat.h"
#include "CommandScript.h"
#include "Config.h"
#include "GameTime.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "StringFormat.h"
#include "Timer.h"
#include "World.h"

#include "PlayerbotAI.h"
#include "PlayerbotAIConfig.h"
#include "PlayerbotFactory.h"
#include "Playerbots.h"
#include "RandomPlayerbotMgr.h"

#include <deque>
#include <mutex>
#include <unordered_map>

using namespace Acore::ChatCommands;

namespace
{
    struct Cfg
    {
        bool enable = true;
        uint32 below = 12;
        uint64 cooldownMs = 12ull * HOUR * IN_MILLISECONDS;
        bool log = true;
    };
    Cfg g_cfg;

    struct Pending
    {
        uint64 rawGuid;
        uint64 sinceMs;
    };
    std::mutex g_queueLock;                       // g_queue is filled from map threads
    std::deque<Pending> g_queue;
    std::unordered_map<uint64, uint64> g_lastMs;  // world thread only: raw guid -> time of the last check
    uint32 g_checked = 0, g_regeared = 0, g_inBand = 0;

    constexpr uint64 RETRY_MS = 120 * IN_MILLISECONDS;

    uint64 NowMs() { return GameTime::GetGameTimeMS().count(); }

    void LoadConfig()
    {
        std::string const p = "BotTactics.PvpLoadout.";
        g_cfg.enable = sConfigMgr->GetOption<bool>(p + "BgRegear", true);
        g_cfg.below = sConfigMgr->GetOption<uint32>(p + "BgRegearBelow", 12);
        g_cfg.cooldownMs = uint64(sConfigMgr->GetOption<uint32>(p + "BgRegearHours", 12)) * HOUR * IN_MILLISECONDS;
        g_cfg.log = sConfigMgr->GetOption<bool>(p + "BgRegearLog", true);
    }

    // Average item level of the equipped pieces (shirt / tabard excluded, empty slots not counted).
    float AvgEquippedIlvl(Player* p)
    {
        uint32 sum = 0, n = 0;
        for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
        {
            if (slot == EQUIPMENT_SLOT_BODY || slot == EQUIPMENT_SLOT_TABARD)
                continue;
            if (Item* it = p->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                if (ItemTemplate const* proto = it->GetTemplate())
                {
                    sum += proto->ItemLevel;
                    ++n;
                }
        }
        return n ? float(sum) / float(n) : 0.0f;
    }

    // Random max-level bot that may be touched (no bench / ladder / war-band ownership).
    bool Candidate(Player* bot)
    {
        if (!bot || !bot->IsInWorld() || !GET_PLAYERBOT_AI(bot) || IsSelfBot(bot))
            return false;
        if (bot->GetLevel() < sWorld->getIntConfig(CONFIG_MAX_PLAYER_LEVEL) || !sRandomPlayerbotMgr.IsRandomBot(bot))
            return false;
        if (PvpLoadout::Pinned(bot->GetGUID()) || BotTactics::GetPvpOverride(bot->GetGUID()) >= 0)
            return false;
        return !BotTactics::IsWarbandMember(bot->GetGUID());
    }

    // true = done with this bot (re-geared, in band, or not applicable); false = retry later (dead / in combat).
    bool Process(Player* bot)
    {
        if (!Candidate(bot) || !bot->InBattleground() || bot->InArena())
            return true;
        if (!bot->IsAlive() || bot->IsInCombat() || bot->IsBeingTeleported())
            return false;

        uint64 const raw = bot->GetGUID().GetRawValue();
        uint64 const now = NowMs();
        auto last = g_lastMs.find(raw);
        if (last != g_lastMs.end() && now - last->second < g_cfg.cooldownMs)
            return true;
        g_lastMs[raw] = now;
        ++g_checked;

        uint32 const cap = PlayerbotFactory::RandomBotItemLevelCap(bot);
        if (!cap)
            return true;
        float const before = AvgEquippedIlvl(bot);
        if (before + float(g_cfg.below) >= float(cap) && before <= float(cap))
        {
            ++g_inBand;
            return true;
        }

        uint32 const quality = sPlayerbotAIConfig.RandomGearQualityLimit > 0
                                   ? uint32(sPlayerbotAIConfig.RandomGearQualityLimit)
                                   : uint32(ITEM_QUALITY_RARE);
        uint32 const t0 = getMSTime();
        PlayerbotFactory::DestroyEquippedGear(bot);
        PlayerbotFactory::AutoGear(bot, quality, cap, false, sPlayerbotAIConfig.TwoRoundsGearInit);
        ++g_regeared;
        if (g_cfg.log)
            LOG_INFO("module", "[BgRegear] {} (class {}, bg {}) band {}: avg ilvl {:.1f} -> {:.1f} ({} ms)",
                     bot->GetName(), uint32(bot->getClass()), uint32(bot->GetBattlegroundTypeId()), cap, before,
                     AvgEquippedIlvl(bot), getMSTimeDiff(t0, getMSTime()));
        return true;
    }

    void Tick()
    {
        Pending job{};
        {
            std::lock_guard<std::mutex> g(g_queueLock);
            if (g_queue.empty())
                return;
            job = g_queue.front();
            g_queue.pop_front();
        }
        Player* bot = ObjectAccessor::FindPlayer(ObjectGuid(job.rawGuid));
        if (!bot)
            return;
        if (!Process(bot) && NowMs() - job.sinceMs < RETRY_MS)
        {
            std::lock_guard<std::mutex> g(g_queueLock);
            g_queue.push_back(job);  // dead / in combat: try again after the others
        }
    }

    class BgRegearWorld : public WorldScript
    {
    public:
        BgRegearWorld() : WorldScript("BotTacticsBgRegearWorld", {WORLDHOOK_ON_UPDATE, WORLDHOOK_ON_AFTER_CONFIG_LOAD}) {}

        void OnAfterConfigLoad(bool /*reload*/) override { LoadConfig(); }

        void OnUpdate(uint32 diff) override
        {
            if (!_loaded)
            {
                _loaded = true;
                LoadConfig();  // OnAfterConfigLoad at startup can fire before this script exists
            }
            _ms += diff;
            if (_ms < 100)
                return;
            _ms = 0;
            Tick();
            if (++_purge >= 6000)  // ~10 min: forget checks older than the cooldown
            {
                _purge = 0;
                uint64 const now = NowMs();
                for (auto it = g_lastMs.begin(); it != g_lastMs.end();)
                    it = now - it->second >= g_cfg.cooldownMs ? g_lastMs.erase(it) : std::next(it);
            }
        }

    private:
        bool _loaded = false;
        uint32 _ms = 0;
        uint32 _purge = 0;
    };

    // Map thread of the entering player: queue only (cheap checks, no gear work here).
    class BgRegearBg : public AllBattlegroundScript
    {
    public:
        BgRegearBg() : AllBattlegroundScript("BotTacticsBgRegearBg", {ALLBATTLEGROUNDHOOK_ON_BATTLEGROUND_BEFORE_ADD_PLAYER}) {}

        void OnBattlegroundBeforeAddPlayer(Battleground* bg, Player* player) override
        {
            if (!g_cfg.enable || !bg || bg->isArena() || !player || !GET_PLAYERBOT_AI(player))
                return;
            std::lock_guard<std::mutex> g(g_queueLock);
            uint64 const raw = player->GetGUID().GetRawValue();
            for (Pending const& p : g_queue)
                if (p.rawGuid == raw)
                    return;
            g_queue.push_back({raw, NowMs()});
        }
    };

    bool HandleStatus(ChatHandler* handler)
    {
        size_t queued = 0;
        {
            std::lock_guard<std::mutex> g(g_queueLock);
            queued = g_queue.size();
        }
        handler->SendSysMessage(Acore::StringFormat(
            "BgRegear: {} | below {} | every {} h | checked {} | in band {} | re-geared {} | queued {} | remembered {}",
            g_cfg.enable ? "ON" : "OFF", g_cfg.below, g_cfg.cooldownMs / (HOUR * IN_MILLISECONDS), g_checked, g_inBand,
            g_regeared, queued, g_lastMs.size()));
        return true;
    }
}

// Sub-table of ".bt" (registered in BotTacticsModule.cpp).
ChatCommandTable BotTacticsBgRegearTable()
{
    return {
        {"status", HandleStatus, SEC_GAMEMASTER, Console::Yes},
    };
}

void AddSC_bot_tactics_bgregear()
{
    new BgRegearWorld();
    new BgRegearBg();
}
