/*
 * mod-bot-tactics - gear care for the owner's COMPANIONS (PvE side).
 *
 * A companion = an alt bot (not a random / addclass bot) whose master is a real player (no PlayerbotAI, or a self-bot)
 * and that sits on the master's OWN account. Other bots are not touched here (see InviteGear.cpp).
 *
 *  1. Item received (trade, loot, master loot, mail, ...): playerbots' own upgrade logic equips it (EquipUpgradesPacketAction,
 *     Playerbots.AutoEquipUpgradeLoot = 1; items above Playerbots.GearMaxItemLevel are skipped for companions). This file notices
 *     the new item in the slot (a 1.5 s check on the bot's own map thread) and enchants + gems that slot through the
 *     factory (PlayerbotFactory::ApplyEnchantAndGemsNew with keepExisting): spec-appropriate, profession-only
 *     enchants only with the profession, nothing already on the item is replaced.
 *  2. One-time pass on the current gear at the companion's first check after login / summon (remembered in the
 *     character setting "btcompanion"); whisper `autoenchant` re-runs it any time, `autoenchant force` also
 *     replaces existing enchants / gems.
 *  3. `autogear <ilvl>` is untouched.
 *
 * Switch: BotTactics.CompanionGear.Enable (1). Log: "[CompanionGear] <bot> equipped|enchanted|gemmed ...".
 * GM test (same code path on any bot): .bt cgear test <bot> | strip <bot> | give <bot> <itemId> | pass <bot> [force] | status
 */
#include "BotTactics.h"

#include "Chat.h"
#include "CharacterCache.h"
#include "CommandScript.h"
#include "Config.h"
#include "DBCStores.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "StringFormat.h"
#include "WorldSession.h"

#include "PlayerbotAI.h"
#include "PlayerbotAIConfig.h"
#include "PlayerbotFactory.h"
#include "Playerbots.h"
#include "RandomPlayerbotMgr.h"

#include <array>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

using namespace Acore::ChatCommands;

namespace
{
    constexpr char const* kSetting = "btcompanion";
    constexpr uint32 kPeriodMs = 1500;
    char const* const kSlotNames[EQUIPMENT_SLOT_END] = {"head",   "neck",    "shoulders", "body",    "chest",   "waist",
                                                         "legs",   "feet",    "wrists",    "hands",   "finger1", "finger2",
                                                         "trinket1", "trinket2", "back",   "mainhand", "offhand", "ranged",
                                                         "tabard"};

    std::atomic<bool> g_enable{true};
    std::atomic<uint32> g_forcedCount{0};
    std::mutex g_mutex;
    std::unordered_set<uint32> g_forced;   // GM test: bots treated as companions

    struct State
    {
        uint32 timer = 0;
        bool inited = false;
        std::array<uint64, EQUIPMENT_SLOT_END> guids{};
    };
    std::unordered_map<uint32, State> g_state;

    bool IsCompanion(Player* bot, PlayerbotAI* ai)
    {
        if (g_forcedCount.load(std::memory_order_relaxed))
        {
            std::lock_guard<std::mutex> l(g_mutex);
            if (g_forced.count(bot->GetGUID().GetCounter()))
                return true;
        }
        Player* m = ai->GetMaster();
        if (!m || m == bot || !bot->GetSession() || !m->GetSession())
            return false;
        if (m->GetSession()->GetAccountId() != bot->GetSession()->GetAccountId())
            return false;
        if (sRandomPlayerbotMgr.IsRandomBot(bot))
            return false;
        return !GET_PLAYERBOT_AI(m) || IsSelfBot(m);
    }

    struct Snap
    {
        uint32 perm = 0;
        uint32 sock[MAX_GEM_SOCKETS] = {0, 0, 0};
    };

    Snap Take(Item* it)
    {
        Snap s;
        s.perm = it->GetEnchantmentId(PERM_ENCHANTMENT_SLOT);
        for (uint8 i = 0; i < MAX_GEM_SOCKETS; ++i)
            s.sock[i] = it->GetEnchantmentId(EnchantmentSlot(SOCK_ENCHANTMENT_SLOT + i));
        return s;
    }

    std::string EnchName(uint32 id)
    {
        SpellItemEnchantmentEntry const* e = sSpellItemEnchantmentStore.LookupEntry(id);
        return e && e->description[0] ? e->description[0] : std::to_string(id);
    }

    // Fills (or, with force, redoes) enchants + gems. onlySlot < 0: every slot. Returns the number of changes.
    uint32 Pass(Player* bot, bool force, int8 onlySlot, uint32* enchanted = nullptr, uint32* gemmed = nullptr)
    {
        if (bot->GetLevel() < sPlayerbotAIConfig.MinEnchantingBotLevel)
            return 0;
        Snap before[EQUIPMENT_SLOT_END];
        for (uint8 s = EQUIPMENT_SLOT_START; s < EQUIPMENT_SLOT_END; ++s)
            if (Item* it = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, s))
                before[s] = Take(it);
        PlayerbotFactory factory(bot, bot->GetLevel());
        factory.ApplyEnchantAndGemsNew(true, false, !force, onlySlot);
        uint32 n = 0;
        for (uint8 s = EQUIPMENT_SLOT_START; s < EQUIPMENT_SLOT_END; ++s)
        {
            Item* it = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, s);
            if (!it)
                continue;
            Snap const now = Take(it);
            if (now.perm != before[s].perm)
            {
                ++n;
                if (enchanted)
                    ++*enchanted;
                LOG_INFO("module", "[CompanionGear] {} enchanted {} ({}) {}", bot->GetName(), kSlotNames[s],
                         it->GetTemplate()->Name1, EnchName(now.perm));
            }
            for (uint8 i = 0; i < MAX_GEM_SOCKETS; ++i)
                if (now.sock[i] != before[s].sock[i])
                {
                    ++n;
                    if (gemmed)
                        ++*gemmed;
                    LOG_INFO("module", "[CompanionGear] {} gemmed {} ({}) socket {} {}", bot->GetName(), kSlotNames[s],
                             it->GetTemplate()->Name1, i + 1, EnchName(now.sock[i]));
                }
        }
        return n;
    }

    void SnapshotSlots(Player* bot, State& st)
    {
        for (uint8 s = EQUIPMENT_SLOT_START; s < EQUIPMENT_SLOT_END; ++s)
        {
            Item* it = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, s);
            st.guids[s] = it ? it->GetGUID().GetRawValue() : 0;
        }
    }

    // Bot's own map thread (Player::Update).
    void Check(Player* bot, State& st)
    {
        if (!bot->IsInWorld() || bot->IsBeingTeleported() || !bot->IsAlive())
            return;
        if (!st.inited)
        {
            st.inited = true;
            if (!bot->GetPlayerSetting(kSetting, 0).value)
            {
                uint32 e = 0, g = 0;
                Pass(bot, false, -1, &e, &g);
                bot->UpdatePlayerSetting(kSetting, 0, 1);
                LOG_INFO("module", "[CompanionGear] {} one-time pass: {} enchanted, {} gemmed", bot->GetName(), e, g);
            }
            SnapshotSlots(bot, st);
            return;
        }
        std::array<uint64, EQUIPMENT_SLOT_END> old = st.guids;
        SnapshotSlots(bot, st);
        for (uint8 s = EQUIPMENT_SLOT_START; s < EQUIPMENT_SLOT_END; ++s)
        {
            if (st.guids[s] == old[s] || !st.guids[s] || s == EQUIPMENT_SLOT_TABARD || s == EQUIPMENT_SLOT_BODY)
                continue;
            bool seenBefore = false;   // moved from the other ring / trinket / weapon slot
            for (uint64 g : old)
                if (g == st.guids[s])
                    seenBefore = true;
            Item* it = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, s);
            if (!it)
                continue;
            if (!seenBefore)
                LOG_INFO("module", "[CompanionGear] {} equipped {} in {}", bot->GetName(), it->GetTemplate()->Name1,
                         kSlotNames[s]);
            Pass(bot, false, int8(s));
        }
    }

    class CompanionGearPlayer : public PlayerScript
    {
    public:
        CompanionGearPlayer() : PlayerScript("BotTacticsCompanionGearPlayer", {PLAYERHOOK_ON_UPDATE, PLAYERHOOK_ON_LOGOUT}) {}

        void OnPlayerUpdate(Player* player, uint32 diff) override
        {
            if (!g_enable.load(std::memory_order_relaxed) || !player)
                return;
            PlayerbotAI* ai = GET_PLAYERBOT_AI(player);
            if (!ai || !IsCompanion(player, ai))
                return;
            std::lock_guard<std::mutex> l(g_mutex);
            State& st = g_state[player->GetGUID().GetCounter()];
            st.timer += diff;
            if (st.timer < kPeriodMs)
                return;
            st.timer = 0;
            Check(player, st);
        }

        void OnPlayerLogout(Player* player) override
        {
            std::lock_guard<std::mutex> l(g_mutex);
            g_state.erase(player->GetGUID().GetCounter());   // next login = a new check (one-time pass is remembered)
        }
    };

    class CompanionGearWorld : public WorldScript
    {
    public:
        CompanionGearWorld() : WorldScript("BotTacticsCompanionGearWorld", {WORLDHOOK_ON_AFTER_CONFIG_LOAD, WORLDHOOK_ON_STARTUP}) {}
        void OnAfterConfigLoad(bool) override { Load(); }
        void OnStartup() override
        {
            Load();
            PlayerbotFactory::autoEnchantHook = &Hook;
            LOG_INFO("module", "[CompanionGear] {}", g_enable ? "enabled" : "disabled");
        }
        static void Load() { g_enable = sConfigMgr->GetOption<bool>("BotTactics.CompanionGear.Enable", false); }

        // `autoenchant [force]` whisper (the bot's map thread, inside its AI update).
        static bool Hook(Player* bot, bool force, std::string& report)
        {
            PlayerbotAI* ai = GET_PLAYERBOT_AI(bot);
            if (!g_enable || !ai || !IsCompanion(bot, ai))
                return false;
            uint32 e = 0, g = 0;
            Pass(bot, force, -1, &e, &g);
            report = Acore::StringFormat("{}: {} enchants, {} gems {}.", force ? "Redone" : "Filled in", e, g,
                                         force ? "(existing ones replaced)" : "(existing ones kept)");
            return true;
        }
    };

    Player* FindBot(ChatHandler* h, std::string const& name)
    {
        Player* bot = ObjectAccessor::FindPlayerByName(name);
        if (!bot || !GET_PLAYERBOT_AI(bot))
        {
            h->SendSysMessage("bot not found online");
            return nullptr;
        }
        return bot;
    }

    bool HandleTest(ChatHandler* h, std::string name)
    {
        Player* bot = FindBot(h, name);
        if (!bot)
            return true;
        {
            std::lock_guard<std::mutex> l(g_mutex);
            g_forced.insert(bot->GetGUID().GetCounter());
            g_forcedCount = uint32(g_forced.size());
            g_state.erase(bot->GetGUID().GetCounter());
        }
        bot->UpdatePlayerSetting(kSetting, 0, 0);
        h->SendSysMessage(Acore::StringFormat("{} is now treated as a companion (one-time pass re-armed).", name));
        return true;
    }

    bool HandleStrip(ChatHandler* h, std::string name)
    {
        Player* bot = FindBot(h, name);
        if (!bot)
            return true;
        uint32 n = 0;
        for (uint8 s = EQUIPMENT_SLOT_START; s < EQUIPMENT_SLOT_END; ++s)
            if (Item* it = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, s))
                for (uint8 e = PERM_ENCHANTMENT_SLOT; e <= PRISMATIC_ENCHANTMENT_SLOT; ++e)
                    if (e != TEMP_ENCHANTMENT_SLOT && it->GetEnchantmentId(EnchantmentSlot(e)))
                    {
                        bot->ApplyEnchantment(it, EnchantmentSlot(e), false);
                        it->ClearEnchantment(EnchantmentSlot(e));
                        ++n;
                    }
        h->SendSysMessage(Acore::StringFormat("{}: {} enchant/gem slots cleared.", name, n));
        return true;
    }

    bool HandleGive(ChatHandler* h, std::string name, uint32 itemId)
    {
        Player* bot = FindBot(h, name);
        if (!bot)
            return true;
        bool const added = bot->AddItem(itemId, 1);
        if (!added)
        {
            h->SendSysMessage("item not added");
            return true;
        }
        // The same call the "item push result" / trade trigger makes.
        GET_PLAYERBOT_AI(bot)->DoSpecificAction("equip upgrade");
        h->SendSysMessage(Acore::StringFormat("gave {}; equip upgrade run (equipped: {})", itemId,
                                               (bot->GetItemByEntry(itemId) && bot->GetItemByEntry(itemId)->IsEquipped()) ? "yes" : "no"));
        return true;
    }

    bool HandlePass(ChatHandler* h, std::string name, Optional<std::string> force)
    {
        Player* bot = FindBot(h, name);
        if (!bot)
            return true;
        uint32 e = 0, g = 0;
        Pass(bot, force && *force == "force", -1, &e, &g);
        h->SendSysMessage(Acore::StringFormat("{}: {} enchanted, {} gemmed", name, e, g));
        return true;
    }

    bool HandleLogin(ChatHandler* h, std::string name)
    {
        ObjectGuid const g = sCharacterCache->GetCharacterGuidByName(name);
        if (!g)
        {
            h->SendSysMessage("no such character");
            return true;
        }
        sRandomPlayerbotMgr.AddPlayerBot(g, 0);
        h->SendSysMessage("login queued (no master)");
        return true;
    }

    bool HandleStatus(ChatHandler* h)
    {
        std::lock_guard<std::mutex> l(g_mutex);
        h->SendSysMessage(Acore::StringFormat("CompanionGear: {} | {} tracked, {} forced", g_enable ? "ON" : "OFF",
                                               g_state.size(), g_forced.size()));
        return true;
    }
}

ChatCommandTable BotTacticsCompanionGearTable()
{
    return {
        {"test", HandleTest, SEC_ADMINISTRATOR, Console::Yes},
        {"strip", HandleStrip, SEC_ADMINISTRATOR, Console::Yes},
        {"give", HandleGive, SEC_ADMINISTRATOR, Console::Yes},
        {"pass", HandlePass, SEC_ADMINISTRATOR, Console::Yes},
        {"login", HandleLogin, SEC_ADMINISTRATOR, Console::Yes},
        {"status", HandleStatus, SEC_GAMEMASTER, Console::Yes},
    };
}

void AddSC_bot_tactics_companiongear()
{
    new CompanionGearPlayer();
    new CompanionGearWorld();
}
