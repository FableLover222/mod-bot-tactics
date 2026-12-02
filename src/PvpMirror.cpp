/*
 * mod-bot-tactics - PvP gear MIRROR for the owner's companions + PvE / PvP gear sets with automatic swap.
 *
 * Owner = a real player (no PlayerbotAI, or a self-bot). Companions = his alt bots (non-random bots of his account, in
 * his PlayerbotMgr). Every few seconds (world thread, between map updates) the owner's equipment, bags and bank are
 * scanned for PvP pieces: Savage / Hateful / Deadly Gladiator items, and any armor / weapon with resilience and
 * ilvl <= MaxItemLevel. For each companion that piece is mirrored once (table bt_pvpmirror remembers it, so the first
 * run is the catch-up of everything the owner already has):
 *   - same slot group and same tier (name prefix; a non-Gladiator resilience piece: resilience items of the same ilvl),
 *   - usable by the companion's class (armor type, weapon skill, relic type), best stat score for its CURRENT spec
 *     (StatsWeightCalculator, PvP weights), so priest gets Satin / Mooncloth, warrior plate, shaman mail;
 *   - weapons: one set per tier (2H, or 1H + shield / off-hand / held), ranged / relic separately, per spec;
 *   - the item is created directly in the companion's bags (soulbound, no cost). Bags full -> mailed (logged).
 * Sets: the mirrored pieces form the PvP overlay (slot -> item guid, table bt_pvpsets). Switching to PvP (PvpLoadout
 * talent switch, or the reconcile below) equips the overlay and remembers the PvE item of each slot; switching back
 * equips the remembered PvE items. New PvE items equipped while in PvE (owner hands them over) update the PvE set.
 * Mirror pieces are locked against the auto-equip-upgrade logic (PlayerbotFactory::equipLockHook): only the set swap
 * wears them. Enchants / gems come from CompanionGear's equip check.
 *
 * Switch: BotTactics.CompanionPvpMirror.Enable (0). Keys: MinItemLevel (130), MaxItemLevel (213), SweepMs (3000),
 * MaxPerSweep (6), MailWhenFull (1), Log (1). Whisper: `pvpgear sync | status`.
 * GM: .bt pvpmirror test <owner> <bot> | give <name> <itemId> | setpvp <bot> <slot> <itemId> | swap <bot> pvp|pve |
 *     reset <bot> | status [bot]. Companions of a race without a CC-break racial always get the medallion in the
 *     PvP set (EnsureMedallion).
 * Log: "[PvpMirror] <bot> got <item> (mirrors <owner item>)", "[PvpMirror] <bot> set swap PvE->PvP".
 */
#include "BotTactics.h"

#include "Bag.h"
#include "Chat.h"
#include "CommandScript.h"
#include "Config.h"
#include "DatabaseEnv.h"
#include "Item.h"
#include "ItemTemplate.h"
#include "Log.h"
#include "Mail.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "StringFormat.h"

#include "PlayerbotAI.h"
#include "PlayerbotAIConfig.h"
#include "PlayerbotFactory.h"
#include "Playerbots.h"
#include "RandomPlayerbotMgr.h"
#include "Mgr/Item/StatsWeightCalculator.h"

#include "PvpLoadout.h"

#include <algorithm>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace Acore::ChatCommands;

namespace
{
    constexpr uint32 kEmpty = 0xFFFFFFFFu;   // overlay: slot must be empty in PvP / pve: slot was empty
    constexpr uint8 kSlots = EQUIPMENT_SLOT_END;

    struct Cfg
    {
        bool enable = false;
        uint32 minIlvl = 130, maxIlvl = 213, periodMs = 3000, maxPerSweep = 6;
        bool mail = true, log = true;
    } g_cfg;

    struct BotSet
    {
        bool loaded = false;
        uint32 pvp[kSlots] = {};
        uint32 pve[kSlots] = {};
        std::unordered_set<uint32> done;        // owner item entries already mirrored
        std::unordered_set<uint32> mirrored;    // item guids (low) created by the mirror
        bool syncRequested = false;
        uint32 failUntilMs = 0;
        uint32 fails = 0;
    };

    std::mutex g_mx;
    std::unordered_map<uint32, BotSet> g_sets;          // bot low guid
    std::unordered_map<uint32, uint32> g_forced;        // bot low guid -> owner low guid (GM test pairs)
    uint32 g_timer = 0;

    char const* const kSlotNames[kSlots] = {"head", "neck", "shoulders", "body", "chest", "waist", "legs", "feet",
                                             "wrists", "hands", "finger1", "finger2", "trinket1", "trinket2", "back",
                                             "mainhand", "offhand", "ranged", "tabard"};

    // ------------------------------------------------------------------------------------------------ item classification
    enum Grp : uint8
    {
        G_NONE, G_HEAD, G_NECK, G_SHOULDER, G_CLOAK, G_CHEST, G_WRIST, G_HANDS, G_WAIST, G_LEGS, G_FEET, G_FINGER,
        G_TRINKET, G_WEAPON, G_RANGED
    };

    Grp GroupOf(uint32 inv)
    {
        switch (inv)
        {
            case INVTYPE_HEAD: return G_HEAD;
            case INVTYPE_NECK: return G_NECK;
            case INVTYPE_SHOULDERS: return G_SHOULDER;
            case INVTYPE_CLOAK: return G_CLOAK;
            case INVTYPE_CHEST:
            case INVTYPE_ROBE: return G_CHEST;
            case INVTYPE_WRISTS: return G_WRIST;
            case INVTYPE_HANDS: return G_HANDS;
            case INVTYPE_WAIST: return G_WAIST;
            case INVTYPE_LEGS: return G_LEGS;
            case INVTYPE_FEET: return G_FEET;
            case INVTYPE_FINGER: return G_FINGER;
            case INVTYPE_TRINKET: return G_TRINKET;
            case INVTYPE_WEAPON:
            case INVTYPE_2HWEAPON:
            case INVTYPE_WEAPONMAINHAND:
            case INVTYPE_WEAPONOFFHAND:
            case INVTYPE_SHIELD:
            case INVTYPE_HOLDABLE: return G_WEAPON;
            case INVTYPE_RANGED:
            case INVTYPE_THROWN:
            case INVTYPE_RANGEDRIGHT:
            case INVTYPE_RELIC: return G_RANGED;
            default: return G_NONE;
        }
    }

    std::string InvList(Grp g)
    {
        switch (g)
        {
            case G_HEAD: return "1";
            case G_NECK: return "2";
            case G_SHOULDER: return "3";
            case G_CLOAK: return "16";
            case G_CHEST: return "5,20";
            case G_WRIST: return "9";
            case G_HANDS: return "10";
            case G_WAIST: return "6";
            case G_LEGS: return "7";
            case G_FEET: return "8";
            case G_FINGER: return "11";
            case G_TRINKET: return "12";
            case G_WEAPON: return "13,17,21,22,14,23";
            case G_RANGED: return "15,25,26,28";
            default: return "0";
        }
    }

    uint8 SingleSlot(Grp g)
    {
        switch (g)
        {
            case G_HEAD: return EQUIPMENT_SLOT_HEAD;
            case G_NECK: return EQUIPMENT_SLOT_NECK;
            case G_SHOULDER: return EQUIPMENT_SLOT_SHOULDERS;
            case G_CLOAK: return EQUIPMENT_SLOT_BACK;
            case G_CHEST: return EQUIPMENT_SLOT_CHEST;
            case G_WRIST: return EQUIPMENT_SLOT_WRISTS;
            case G_HANDS: return EQUIPMENT_SLOT_HANDS;
            case G_WAIST: return EQUIPMENT_SLOT_WAIST;
            case G_LEGS: return EQUIPMENT_SLOT_LEGS;
            case G_FEET: return EQUIPMENT_SLOT_FEET;
            case G_RANGED: return EQUIPMENT_SLOT_RANGED;
            default: return EQUIPMENT_SLOT_END;
        }
    }

    bool IsBodyArmor(uint32 inv)
    {
        switch (inv)
        {
            case INVTYPE_HEAD: case INVTYPE_SHOULDERS: case INVTYPE_CHEST: case INVTYPE_ROBE: case INVTYPE_LEGS:
            case INVTYPE_HANDS: case INVTYPE_WAIST: case INVTYPE_FEET: case INVTYPE_WRISTS:
                return true;
            default:
                return false;
        }
    }

    uint8 BestArmor(uint8 cls)
    {
        switch (cls)
        {
            case CLASS_WARRIOR: case CLASS_PALADIN: case CLASS_DEATH_KNIGHT: return ITEM_SUBCLASS_ARMOR_PLATE;
            case CLASS_HUNTER: case CLASS_SHAMAN: return ITEM_SUBCLASS_ARMOR_MAIL;
            case CLASS_ROGUE: case CLASS_DRUID: return ITEM_SUBCLASS_ARMOR_LEATHER;
            default: return ITEM_SUBCLASS_ARMOR_CLOTH;
        }
    }

    // 0 Savage, 1 Hateful, 2 Deadly, -1 not a Gladiator item
    int GladTier(ItemTemplate const* p)
    {
        if (!p || p->ItemLevel < 190)
            return -1;
        std::string const& n = p->Name1;
        if (n.rfind("Savage Gladiator", 0) == 0) return 0;
        if (n.rfind("Hateful Gladiator", 0) == 0) return 1;
        if (n.rfind("Deadly Gladiator", 0) == 0) return 2;
        return -1;
    }

    char const* const kTierPrefix[3] = {"Savage Gladiator", "Hateful Gladiator", "Deadly Gladiator"};

    bool HasResilience(ItemTemplate const* p)
    {
        for (uint32 i = 0; i < p->StatsCount && i < MAX_ITEM_PROTO_STATS; ++i)
            if (p->ItemStat[i].ItemStatType == ITEM_MOD_RESILIENCE_RATING && p->ItemStat[i].ItemStatValue > 0)
                return true;
        return false;
    }

    bool IsPvpProto(ItemTemplate const* p)
    {
        if (!p || (p->Class != ITEM_CLASS_ARMOR && p->Class != ITEM_CLASS_WEAPON) || GroupOf(p->InventoryType) == G_NONE)
            return false;
        if (p->ItemLevel > g_cfg.maxIlvl)
            return false;
        if (GladTier(p) >= 0)
            return true;
        return p->ItemLevel >= g_cfg.minIlvl && HasResilience(p);
    }

    std::string ItemName(uint32 entry)
    {
        ItemTemplate const* p = sObjectMgr->GetItemTemplate(entry);
        return p ? Acore::StringFormat("{} [{}]", p->Name1, entry) : std::to_string(entry);
    }

    bool IsMedallion(ItemTemplate const* p) { return p->InventoryType == INVTYPE_TRINKET && p->Name1.rfind("Medallion of the", 0) == 0; }

    // ------------------------------------------------------------------------------------------------ candidate pools
    std::vector<uint32> const& Pool(std::string const& key, std::string const& where)
    {
        static std::unordered_map<std::string, std::vector<uint32>> cache;
        auto it = cache.find(key);
        if (it != cache.end())
            return it->second;
        std::vector<uint32> out;
        if (QueryResult r = WorldDatabase.Query("SELECT entry FROM item_template WHERE {}", where))
            do { out.push_back((*r)[0].Get<uint32>()); } while (r->NextRow());
        return cache.emplace(key, std::move(out)).first->second;
    }

    std::vector<uint32> const& GladPool(int tier, Grp g)
    {
        return Pool(Acore::StringFormat("g{}_{}", tier, uint32(g)),
                    Acore::StringFormat("name LIKE '{}%' AND ItemLevel >= 190 AND InventoryType IN ({})", kTierPrefix[tier], InvList(g)));
    }

    std::vector<uint32> const& ResilPool(uint32 ilvl, Grp g)
    {
        std::string stat;
        for (int i = 1; i <= 10; ++i)
            stat += Acore::StringFormat("{}stat_type{}=35", i > 1 ? " OR " : "", i);
        return Pool(Acore::StringFormat("r{}_{}", ilvl, uint32(g)),
                    Acore::StringFormat("({}) AND ItemLevel = {} AND InventoryType IN ({}) AND (class = 4 OR class = 2)", stat, ilvl, InvList(g)));
    }

    std::vector<uint32> const& MedallionPool()
    {
        return Pool("medallion", "name IN ('Medallion of the Alliance', 'Medallion of the Horde') AND InventoryType = 12");
    }

    bool Usable(Player* bot, ItemTemplate const* p)
    {
        InventoryResult r = bot->CanUseItem(p);
        if (r != EQUIP_ERR_OK && r != EQUIP_ERR_CANT_EQUIP_LEVEL_I)
            return false;
        if (p->Class == ITEM_CLASS_ARMOR && IsBodyArmor(p->InventoryType) && p->SubClass != BestArmor(bot->getClass()))
            return false;
        if (p->Class == ITEM_CLASS_WEAPON || (p->Class == ITEM_CLASS_ARMOR && p->SubClass == ITEM_SUBCLASS_ARMOR_SHIELD))
            if (uint32 sk = p->GetSkill())
                if (!bot->HasSkill(sk))
                    return false;
        return true;
    }

    using Scored = std::pair<float, uint32>;

    // Usable pool entries of the tier / ilvl of the owner piece, best score first.
    std::vector<Scored> Ranked(Player* bot, StatsWeightCalculator& calc, ItemTemplate const* src, Grp g)
    {
        std::vector<Scored> out;
        auto fill = [&](std::vector<uint32> const& pool)
        {
            for (uint32 e : pool)
                if (ItemTemplate const* p = sObjectMgr->GetItemTemplate(e))
                    if (Usable(bot, p) && p->ItemLevel <= g_cfg.maxIlvl)
                        out.push_back({calc.CalculateItem(e), e});
        };
        if (IsMedallion(src))
            fill(MedallionPool());
        else if (int t = GladTier(src); t >= 0)
        {
            fill(GladPool(t, g));
            if (out.empty() && t != 1)
                fill(GladPool(1, g));
        }
        else
            fill(ResilPool(src->ItemLevel, g));
        std::sort(out.begin(), out.end(), [](Scored const& a, Scored const& b) { return a.first > b.first; });
        return out;
    }

    // ------------------------------------------------------------------------------------------------ persistence
    void EnsureTables()
    {
        CharacterDatabase.DirectExecute(
            "CREATE TABLE IF NOT EXISTS `bt_pvpmirror` (`bot` INT UNSIGNED NOT NULL, `owner_entry` INT UNSIGNED NOT NULL, "
            "`bot_entry` INT UNSIGNED NOT NULL, `item_guid` INT UNSIGNED NOT NULL, `at` DATETIME NOT NULL, "
            "PRIMARY KEY (`bot`, `owner_entry`)) ENGINE=InnoDB");
        CharacterDatabase.DirectExecute(
            "CREATE TABLE IF NOT EXISTS `bt_pvpsets` (`bot` INT UNSIGNED NOT NULL, `slot` TINYINT UNSIGNED NOT NULL, "
            "`pvp` INT UNSIGNED NOT NULL, `pve` INT UNSIGNED NOT NULL, PRIMARY KEY (`bot`, `slot`)) ENGINE=InnoDB");
    }

    // World thread only (synchronous query).
    BotSet& Load(uint32 guid)
    {
        BotSet& s = g_sets[guid];
        if (s.loaded)
            return s;
        s.loaded = true;
        if (QueryResult r = CharacterDatabase.Query("SELECT owner_entry, item_guid FROM bt_pvpmirror WHERE bot = {}", guid))
            do
            {
                s.done.insert((*r)[0].Get<uint32>());
                if (uint32 g = (*r)[1].Get<uint32>())
                    s.mirrored.insert(g);
            } while (r->NextRow());
        if (QueryResult r = CharacterDatabase.Query("SELECT slot, pvp, pve FROM bt_pvpsets WHERE bot = {}", guid))
            do
            {
                uint32 slot = (*r)[0].Get<uint8>();
                if (slot < kSlots)
                {
                    s.pvp[slot] = (*r)[1].Get<uint32>();
                    s.pve[slot] = (*r)[2].Get<uint32>();
                }
            } while (r->NextRow());
        return s;
    }

    void SaveSlot(uint32 bot, BotSet const& s, uint8 slot)
    {
        if (!s.pvp[slot] && !s.pve[slot])
            CharacterDatabase.Execute("DELETE FROM bt_pvpsets WHERE bot = {} AND slot = {}", bot, slot);
        else
            CharacterDatabase.Execute("REPLACE INTO bt_pvpsets (bot, slot, pvp, pve) VALUES ({}, {}, {}, {})", bot, slot,
                                      s.pvp[slot], s.pve[slot]);
    }

    // ------------------------------------------------------------------------------------------------ equipment helpers
    Item* ByGuid(Player* bot, uint32 low)
    {
        if (!low || low == kEmpty)
            return nullptr;
        return bot->GetItemByGuid(ObjectGuid::Create<HighGuid::Item>(low));
    }

    uint32 Low(Item* it) { return it ? it->GetGUID().GetCounter() : 0; }

    bool Equip(Player* bot, Item* item, uint8 slot)
    {
        Item* cur = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
        if (cur == item)
            return true;
        uint16 dest = 0;
        if (InventoryResult r = bot->CanEquipItem(slot, dest, item, true); r != EQUIP_ERR_OK)
        {
            LOG_INFO("module", "[PvpMirror] {}: cannot equip {} in {} (InventoryResult {}{})", bot->GetName(),
                     item->GetTemplate()->Name1, kSlotNames[slot], uint32(r), bot->IsInCombat() ? ", in combat" : "");
            return false;
        }
        bot->SwapItem(item->GetPos(), dest);
        return bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot) == item;
    }

    bool UnequipToBag(Player* bot, uint8 slot)
    {
        Item* it = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
        if (!it)
            return true;
        ItemPosCountVec dest;
        if (bot->CanStoreItem(NULL_SLOT, NULL_SLOT, dest, it, false) != EQUIP_ERR_OK)
            return false;
        bot->RemoveItem(INVENTORY_SLOT_BAG_0, slot, true);
        bot->StoreItem(dest, it, true);
        return true;
    }

    void ClearOffhandForTwoHand(Player* bot, Item* mh)
    {
        if (mh && mh->GetTemplate()->InventoryType == INVTYPE_2HWEAPON && !bot->CanTitanGrip())
            UnequipToBag(bot, EQUIPMENT_SLOT_OFFHAND);
    }

    bool IsMirrorGuid(BotSet const& s, uint32 low) { return low && s.mirrored.count(low); }

    // Apply the set of `to` (PvP: overlay on, remembering the PvE pieces; PvE: remembered pieces back). Returns changes.
    uint32 ApplySet(Player* bot, BotSet& s, PvpLoadout::Mode to, char const* why)
    {
        uint32 const botLow = bot->GetGUID().GetCounter();
        uint32 changed = 0, failed = 0;
        static constexpr uint8 kOrder[] = {0, 1, 2, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 17, 16, 15};
        // weapons: off-hand first when the target main hand is two-handed / the overlay wants it empty; main hand then off-hand
        std::vector<uint8> order(std::begin(kOrder), std::end(kOrder));
        if (to == PvpLoadout::Mode::PvP)
            order.erase(std::remove(order.begin(), order.end(), uint8(16)), order.end()),
                order.erase(std::remove(order.begin(), order.end(), uint8(15)), order.end()),
                order.push_back(s.pvp[EQUIPMENT_SLOT_OFFHAND] == kEmpty ? 16 : 15),
                order.push_back(s.pvp[EQUIPMENT_SLOT_OFFHAND] == kEmpty ? 15 : 16);
        else
        {
            order.erase(std::remove(order.begin(), order.end(), uint8(16)), order.end());
            order.erase(std::remove(order.begin(), order.end(), uint8(15)), order.end());
            Item* wantMh = ByGuid(bot, s.pve[EQUIPMENT_SLOT_MAINHAND]);
            bool const mh2h = wantMh && wantMh->GetTemplate()->InventoryType == INVTYPE_2HWEAPON;
            order.push_back(mh2h ? 16 : 15);
            order.push_back(mh2h ? 15 : 16);
        }
        for (uint8 slot : order)
        {
            if (slot >= kSlots || !s.pvp[slot])
                continue;
            Item* cur = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
            if (to == PvpLoadout::Mode::PvP)
            {
                if (s.pvp[slot] == kEmpty)
                {
                    if (cur && !IsMirrorGuid(s, Low(cur)))
                    {
                        s.pve[slot] = Low(cur);
                        SaveSlot(botLow, s, slot);
                    }
                    else if (!cur)
                    {
                        s.pve[slot] = kEmpty;
                        SaveSlot(botLow, s, slot);
                    }
                    if (cur && !UnequipToBag(bot, slot))
                        ++failed;
                    else if (cur)
                        ++changed;
                    continue;
                }
                Item* it = ByGuid(bot, s.pvp[slot]);
                if (!it)
                {
                    LOG_INFO("module", "[PvpMirror] {} lost its PvP piece in {} (guid {}); slot dropped from the set",
                             bot->GetName(), kSlotNames[slot], s.pvp[slot]);
                    s.pvp[slot] = 0;
                    SaveSlot(botLow, s, slot);
                    continue;
                }
                // a set piece this bot can never wear (an off-hand weapon without dual wield: Blue's Swiftblade,
                // InventoryResult 14 on every pass) leaves the set instead of failing forever
                if (slot == EQUIPMENT_SLOT_OFFHAND && !bot->CanDualWield() &&
                    it->GetTemplate()->Class == ITEM_CLASS_WEAPON)
                {
                    LOG_INFO("module", "[PvpMirror] {}: {} cannot be dual wielded, off-hand dropped from the set",
                             bot->GetName(), ItemName(it->GetEntry()));
                    s.pvp[slot] = 0;
                    SaveSlot(botLow, s, slot);
                    continue;
                }
                if (cur == it)
                    continue;
                uint32 const newPve = cur ? (IsMirrorGuid(s, Low(cur)) ? s.pve[slot] : Low(cur)) : kEmpty;
                if (newPve != s.pve[slot])
                {
                    s.pve[slot] = newPve;
                    SaveSlot(botLow, s, slot);
                }
                if (slot == EQUIPMENT_SLOT_MAINHAND)
                    ClearOffhandForTwoHand(bot, it);
                if (Equip(bot, it, slot))
                    ++changed;
                else
                    ++failed;
            }
            else
            {
                if (cur && !IsMirrorGuid(s, Low(cur)))
                    continue;   // not wearing a mirror piece here
                uint32 const want = s.pve[slot];
                if (!want || (!cur && want == kEmpty))
                    continue;
                if (cur && Low(cur) == want)
                    continue;   // the same piece in both sets (setgear)
                if (want == kEmpty)
                {
                    if (UnequipToBag(bot, slot))
                        ++changed;
                    else
                        ++failed;
                    continue;
                }
                Item* it = ByGuid(bot, want);
                if (!it)
                {
                    s.pve[slot] = 0;   // the PvE piece is gone (sold / regeared): keep what is worn
                    SaveSlot(botLow, s, slot);
                    continue;
                }
                if (slot == EQUIPMENT_SLOT_MAINHAND)
                    ClearOffhandForTwoHand(bot, it);
                if (Equip(bot, it, slot))
                    ++changed;
                else
                    ++failed;
            }
        }
        bot->AutoUnequipOffhandIfNeed();
        if (g_cfg.log && (changed || failed))
            LOG_INFO("module", "[PvpMirror] {} set swap {} ({}): {} slots changed, {} failed", bot->GetName(),
                     to == PvpLoadout::Mode::PvP ? "PvE->PvP" : "PvP->PvE", why, changed, failed);
        return changed;
    }

    bool HasOverlay(BotSet const& s)
    {
        for (uint8 i = 0; i < kSlots; ++i)
            if (s.pvp[i])
                return true;
        return false;
    }

    // ------------------------------------------------------------------------------------------------ mirroring
    enum class Res { Given, Skipped, NoCandidate, NoSpace };

    Item* Create(Player* bot, BotSet& s, uint32 entry, bool& mailed, std::string const& why)
    {
        ItemPosCountVec dest;
        if (bot->CanStoreNewItem(NULL_SLOT, NULL_SLOT, dest, entry, 1) == EQUIP_ERR_OK)
        {
            Item* it = bot->StoreNewItem(dest, entry, true, Item::GenerateItemRandomPropertyId(entry));
            if (it)
                s.mirrored.insert(Low(it));
            return it;
        }
        if (!g_cfg.mail)
            return nullptr;
        if (Item* mi = Item::CreateItem(entry, 1, bot))
        {
            CharacterDatabaseTransaction trans = CharacterDatabase.BeginTransaction();
            mi->SaveToDB(trans);
            MailDraft("PvP gear", "A mirrored PvP piece (your bags were full).")
                .AddItem(mi)
                .SendMailTo(trans, MailReceiver(bot), MailSender(MAIL_NORMAL, bot->GetGUID().GetCounter(), MAIL_STATIONERY_GM));
            CharacterDatabase.CommitTransaction(trans);
            s.mirrored.insert(Low(mi));
            mailed = true;
            LOG_WARN("module", "[PvpMirror] {} bags full: {} mailed ({})", bot->GetName(), entry, why);
        }
        return nullptr;
    }

    uint32 OverlayIlvl(Player* bot, BotSet const& s, uint8 slot)
    {
        if (!s.pvp[slot] || s.pvp[slot] == kEmpty)
            return 0;
        Item* it = ByGuid(bot, s.pvp[slot]);
        return it ? it->GetTemplate()->ItemLevel : 0;
    }

    void Announce(Player* bot, uint32 got, uint32 ownerEntry, char const* where)
    {
        if (g_cfg.log)
            LOG_INFO("module", "[PvpMirror] {} got {} (mirrors {}) -> {}", bot->GetName(), ItemName(got), ItemName(ownerEntry), where);
    }

    Res MirrorPiece(Player* bot, BotSet& s, StatsWeightCalculator& calc, uint32 ownerEntry, ItemTemplate const* src, bool& mailed)
    {
        uint32 const botLow = bot->GetGUID().GetCounter();
        Grp const g = GroupOf(src->InventoryType);
        std::string const why = ItemName(ownerEntry);

        auto record = [&](uint32 entry, Item* it)
        {
            CharacterDatabase.Execute("REPLACE INTO bt_pvpmirror (bot, owner_entry, bot_entry, item_guid, at) VALUES ({}, {}, {}, {}, NOW())",
                                      botLow, ownerEntry, entry, Low(it));
        };
        // an item of the entry the bot already owns is adopted instead of duplicated
        auto owned = [&](uint32 entry) -> Item* { return bot->GetItemByEntry(entry); };

        if (g == G_WEAPON)
        {
            calc.SetPvpOffense(false);
            std::vector<Scored> ranked = Ranked(bot, calc, src, g);
            if (ranked.empty())
                return Res::NoCandidate;
            bool const dw = bot->CanDualWield();
            Scored best2h{-1.f, 0}, bestMh{-1.f, 0}, bestOh{-1.f, 0};
            for (Scored const& sc : ranked)
            {
                ItemTemplate const* p = sObjectMgr->GetItemTemplate(sc.second);
                switch (p->InventoryType)
                {
                    case INVTYPE_2HWEAPON: if (sc.first > best2h.first) best2h = sc; break;
                    case INVTYPE_WEAPON:
                    case INVTYPE_WEAPONMAINHAND: if (sc.first > bestMh.first) bestMh = sc; break;
                    default: break;
                }
            }
            for (Scored const& sc : ranked)
            {
                ItemTemplate const* p = sObjectMgr->GetItemTemplate(sc.second);
                // (2026-12-02: Blue, a mage, got Wrathful Gladiator's Swiftblade - an off-hand-only weapon - and every
                // reconcile pass failed with InventoryResult 14) an off-hand WEAPON needs dual wield too
                bool ok = p->InventoryType == INVTYPE_SHIELD || p->InventoryType == INVTYPE_HOLDABLE ||
                          (dw && p->InventoryType == INVTYPE_WEAPONOFFHAND) ||
                          (dw && p->InventoryType == INVTYPE_WEAPON && sc.second != bestMh.second);
                if (ok && sc.first > 0.f && sc.first > bestOh.first)
                    bestOh = sc;
            }
            float const totalB = (bestMh.second ? bestMh.first : -1.f) + (bestMh.second && bestOh.second ? bestOh.first : 0.f);
            bool const use2h = best2h.second && (!bestMh.second || best2h.first > totalB);
            uint32 const mhEntry = use2h ? best2h.second : bestMh.second;
            if (!mhEntry)
                return Res::NoCandidate;
            uint32 const ohEntry = use2h ? 0 : bestOh.second;
            uint32 const newIlvl = sObjectMgr->GetItemTemplate(mhEntry)->ItemLevel;
            if (OverlayIlvl(bot, s, EQUIPMENT_SLOT_MAINHAND) >= newIlvl)
                return Res::Skipped;
            // the whole set or nothing: both pieces need a bag slot
            Item* mh = owned(mhEntry) && !owned(mhEntry)->IsEquipped() ? owned(mhEntry) : Create(bot, s, mhEntry, mailed, why);
            if (!mh)
                return mailed ? Res::Given : Res::NoSpace;
            Item* oh = nullptr;
            if (ohEntry)
                oh = (owned(ohEntry) && !owned(ohEntry)->IsEquipped()) ? owned(ohEntry) : Create(bot, s, ohEntry, mailed, why);
            s.pvp[EQUIPMENT_SLOT_MAINHAND] = Low(mh);
            s.pvp[EQUIPMENT_SLOT_OFFHAND] = oh ? Low(oh) : (use2h || !ohEntry ? kEmpty : 0);
            SaveSlot(botLow, s, EQUIPMENT_SLOT_MAINHAND);
            SaveSlot(botLow, s, EQUIPMENT_SLOT_OFFHAND);
            record(mhEntry, mh);
            Announce(bot, mhEntry, ownerEntry, "mainhand");
            if (ohEntry)
                Announce(bot, ohEntry, ownerEntry, "offhand");
            return Res::Given;
        }

        calc.SetPvpOffense(true);
        std::vector<Scored> ranked = Ranked(bot, calc, src, g);
        if (g == G_RANGED)
            calc.SetPvpOffense(false);
        if (ranked.empty())
            return Res::NoCandidate;

        uint8 slots[2] = {SingleSlot(g), EQUIPMENT_SLOT_END};
        if (g == G_FINGER) { slots[0] = EQUIPMENT_SLOT_FINGER1; slots[1] = EQUIPMENT_SLOT_FINGER2; }
        if (g == G_TRINKET) { slots[0] = EQUIPMENT_SLOT_TRINKET1; slots[1] = EQUIPMENT_SLOT_TRINKET2; }
        // best candidate that is not already the overlay piece of one of the slots
        uint32 entry = 0;
        for (Scored const& sc : ranked)
        {
            bool taken = false;
            for (uint8 sl : slots)
                if (sl < kSlots)
                    if (Item* o = ByGuid(bot, s.pvp[sl]))
                        if (o->GetEntry() == sc.second)
                            taken = true;
            if (!taken)
            {
                entry = sc.second;
                break;
            }
        }
        if (!entry)
            return Res::Skipped;
        uint32 const ilvl = sObjectMgr->GetItemTemplate(entry)->ItemLevel;
        // slot: an empty overlay slot, else the one with the lower ilvl when the new piece beats it
        uint8 target = EQUIPMENT_SLOT_END;
        uint32 lowest = 0xFFFFFFFF;
        for (uint8 sl : slots)
        {
            if (sl >= kSlots)
                continue;
            uint32 cur = s.pvp[sl] ? OverlayIlvl(bot, s, sl) : 0;
            if (cur < lowest)
            {
                lowest = cur;
                target = sl;
            }
        }
        if (target >= kSlots || lowest >= ilvl)
            return Res::Skipped;
        Item* it = owned(entry) && !owned(entry)->IsEquipped() ? owned(entry) : Create(bot, s, entry, mailed, why);
        if (!it)
            return mailed ? Res::Given : Res::NoSpace;
        s.pvp[target] = Low(it);
        SaveSlot(botLow, s, target);
        record(entry, it);
        Announce(bot, entry, ownerEntry, kSlotNames[target]);
        return Res::Given;
    }

    void CollectOwner(Player* p, std::vector<uint32>& out)
    {
        std::set<uint32> seen;
        auto add = [&](Item* it)
        {
            if (it && IsPvpProto(it->GetTemplate()) && seen.insert(it->GetEntry()).second)
                out.push_back(it->GetEntry());
        };
        for (uint8 i = EQUIPMENT_SLOT_START; i < EQUIPMENT_SLOT_END; ++i)
            add(p->GetItemByPos(INVENTORY_SLOT_BAG_0, i));
        for (uint8 i = INVENTORY_SLOT_ITEM_START; i < INVENTORY_SLOT_ITEM_END; ++i)
            add(p->GetItemByPos(INVENTORY_SLOT_BAG_0, i));
        for (uint8 i = BANK_SLOT_ITEM_START; i < BANK_SLOT_ITEM_END; ++i)
            add(p->GetItemByPos(INVENTORY_SLOT_BAG_0, i));
        auto bags = [&](uint8 from, uint8 to)
        {
            for (uint8 b = from; b < to; ++b)
                if (Bag* bag = p->GetBagByPos(b))
                    for (uint32 j = 0; j < bag->GetBagSize(); ++j)
                        add(bag->GetItemByPos(j));
        };
        bags(INVENTORY_SLOT_BAG_START, INVENTORY_SLOT_BAG_END);
        bags(BANK_SLOT_BAG_START, BANK_SLOT_BAG_END);
    }

    // Mirror all of `ownerEntries` that this bot has not got yet. World thread. Returns items given.
    uint32 MirrorBot(Player* bot, std::vector<uint32> const& ownerEntries, uint32 maxGive, std::string* report = nullptr)
    {
        BotSet& s = Load(bot->GetGUID().GetCounter());
        StatsWeightCalculator calc(bot);
        calc.SetPvpSpec(true);
        uint32 given = 0;
        for (uint32 oe : ownerEntries)
        {
            if (given >= maxGive)
                break;
            if (s.done.count(oe))
                continue;
            ItemTemplate const* src = sObjectMgr->GetItemTemplate(oe);
            if (!src)
                continue;
            bool mailed = false;
            Res r = MirrorPiece(bot, s, calc, oe, src, mailed);
            if (r == Res::NoSpace)
            {
                if (report)
                    *report += " bags full;";
                break;
            }
            s.done.insert(oe);
            if (r != Res::Given)
            {
                CharacterDatabase.Execute("REPLACE INTO bt_pvpmirror (bot, owner_entry, bot_entry, item_guid, at) VALUES ({}, {}, 0, 0, NOW())",
                                          bot->GetGUID().GetCounter(), oe);
                if (g_cfg.log && r == Res::NoCandidate)
                    LOG_INFO("module", "[PvpMirror] {}: no usable match for {} ({})", bot->GetName(), ItemName(oe),
                             bot->getClass());
            }
            else
                ++given;
        }
        return given;
    }

    // Puts `it` into PvP overlay slot `slot` as a mirror piece (persisted, so it stays locked against the auto-equip logic and
    // the set swap wears it after a restart) and wears it at once when the bot is in PvP mode.
    void SetOverlay(Player* bot, BotSet& s, uint8 slot, Item* it, uint32 entry, char const* why)
    {
        uint32 const botLow = bot->GetGUID().GetCounter();
        s.mirrored.insert(Low(it));
        CharacterDatabase.Execute("REPLACE INTO bt_pvpmirror (bot, owner_entry, bot_entry, item_guid, at) VALUES ({}, {}, {}, {}, NOW())",
                                  botLow, 4000000000u + uint32(slot) * 1000000u + entry, entry, Low(it));
        s.pvp[slot] = Low(it);
        SaveSlot(botLow, s, slot);
        if (PvpLoadout::Current(bot) == PvpLoadout::Mode::PvP)
            ApplySet(bot, s, PvpLoadout::Mode::PvP, why);
    }

    // Owner 2026-12-02 (Nature, night elf, and Mia, draenei, fought arenas without any CC break: the mirror copies the
    // owner's trinkets and Red, a human, has none): a companion whose race has no CC-break racial (Every Man for Himself =
    // human, Will of the Forsaken = undead) always carries the best medallion of its faction (item level <= MaxItemLevel)
    // in its PvP set. A lower medallion in the set is replaced; otherwise it takes the first trinket slot and the piece
    // there moves to the second slot when that one is empty or lower. Retail 3.3.5: the PvP medallion and EMFH / WotF
    // are the CC breaks (warcraft.wiki.gg Medallion_of_the_Alliance, Every_Man_for_Himself).
    void EnsureMedallion(Player* bot, BotSet& s)
    {
        uint8 const race = bot->getRace();
        if (race == RACE_HUMAN || race == RACE_UNDEAD_PLAYER || !HasOverlay(s) || bot->GetLevel() < 70)
            return;
        uint32 best = 0, bestIlvl = 0;
        for (uint32 e : MedallionPool())
            if (ItemTemplate const* p = sObjectMgr->GetItemTemplate(e))
                if (Usable(bot, p) && p->ItemLevel <= g_cfg.maxIlvl && p->ItemLevel > bestIlvl)
                {
                    best = e;
                    bestIlvl = p->ItemLevel;
                }
        if (!best)
            return;
        uint8 const t1 = EQUIPMENT_SLOT_TRINKET1, t2 = EQUIPMENT_SLOT_TRINKET2;
        uint8 target = EQUIPMENT_SLOT_END;
        for (uint8 sl : {t1, t2})
            if (Item* o = ByGuid(bot, s.pvp[sl]))
                if (IsMedallion(o->GetTemplate()))
                {
                    if (o->GetTemplate()->ItemLevel >= bestIlvl)
                        return;   // already in the set
                    target = sl;
                }
        Item* it = bot->GetItemByEntry(best);
        if (it && it->IsEquipped() && it->GetSlot() != t1 && it->GetSlot() != t2)
            it = nullptr;
        bool mailed = false;
        if (!it)
            it = Create(bot, s, best, mailed, "medallion (no CC-break racial)");
        if (!it)
            return;
        if (target == EQUIPMENT_SLOT_END)
        {
            target = t1;
            uint32 const old1 = s.pvp[t1];
            if (old1 && old1 != kEmpty && Low(it) != old1 && OverlayIlvl(bot, s, t2) < OverlayIlvl(bot, s, t1))
            {
                s.pvp[t2] = old1;
                SaveSlot(bot->GetGUID().GetCounter(), s, t2);
            }
        }
        LOG_INFO("module", "[PvpMirror] {} (race {}) got {} in its PvP set ({})", bot->GetName(), uint32(race), ItemName(best),
                 kSlotNames[target]);
        SetOverlay(bot, s, target, it, best, "medallion");
    }

    // Keeps the set and the worn gear consistent with the talent mode (also learns new PvE pieces).
    void Reconcile(Player* bot, BotSet& s)
    {
        if (!HasOverlay(s) || !PvpLoadout::CanSwitchNow(bot))
            return;
        uint32 const now = uint32(PvpLoadout::NowMs());
        if (s.failUntilMs && now < s.failUntilMs)
            return;
        uint32 const botLow = bot->GetGUID().GetCounter();
        bool const pvp = PvpLoadout::Current(bot) == PvpLoadout::Mode::PvP;
        bool need = false;
        for (uint8 sl = 0; sl < kSlots; ++sl)
        {
            if (!s.pvp[sl])
                continue;
            Item* cur = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, sl);
            bool const mirror = IsMirrorGuid(s, Low(cur));
            if (!pvp)
            {
                if (cur && !mirror && s.pve[sl] != Low(cur))   // a new PvE piece (the owner handed one over)
                {
                    s.pve[sl] = Low(cur);
                    SaveSlot(botLow, s, sl);
                }
                else if (!cur && s.pve[sl] != kEmpty && s.pve[sl] != 0)
                {
                    if (ByGuid(bot, s.pve[sl]))
                        need = true;   // the PvE piece waits in the bags (off-hand taken off for a two-hander)
                    else
                    {
                        s.pve[sl] = kEmpty;
                        SaveSlot(botLow, s, sl);
                    }
                }
                if (mirror && s.pve[sl] && s.pve[sl] != Low(cur))
                    need = true;   // a mirror piece is worn outside PvP (not one the GM set for both modes)
            }
            else
            {
                if (s.pvp[sl] == kEmpty ? cur != nullptr : cur != ByGuid(bot, s.pvp[sl]))
                    need = true;
            }
        }
        if (!need)
            return;
        uint32 const changed = ApplySet(bot, s, pvp ? PvpLoadout::Mode::PvP : PvpLoadout::Mode::PvE, "reconcile");
        if (!changed)
        {
            s.fails = std::min<uint32>(s.fails + 1, 6);
            s.failUntilMs = now + 30000 * s.fails;
        }
        else
            s.fails = s.failUntilMs = 0;
    }

    bool CompanionOf(Player* owner, Player* bot)
    {
        return bot && bot != owner && bot->IsInWorld() && !bot->IsBeingTeleported() && bot->GetSession() && owner->GetSession() &&
               bot->GetSession()->GetAccountId() == owner->GetSession()->GetAccountId() && !sRandomPlayerbotMgr.IsRandomBot(bot);
    }

    // One sweep (world thread).
    void Sweep(bool all)
    {
        std::unordered_map<uint32, std::vector<uint32>> ownerCache;
        auto ownerEntries = [&](Player* o) -> std::vector<uint32> const&
        {
            auto it = ownerCache.find(o->GetGUID().GetCounter());
            if (it == ownerCache.end())
            {
                it = ownerCache.emplace(o->GetGUID().GetCounter(), std::vector<uint32>()).first;
                CollectOwner(o, it->second);
            }
            return it->second;
        };
        auto handle = [&](Player* owner, Player* bot)
        {
            BotSet& s = Load(bot->GetGUID().GetCounter());
            bool const sync = s.syncRequested;
            std::string rep;
            uint32 given = MirrorBot(bot, ownerEntries(owner), sync ? 200 : g_cfg.maxPerSweep, &rep);
            EnsureMedallion(bot, s);
            Reconcile(bot, s);
            if (sync)
            {
                s.syncRequested = false;
                if (PlayerbotAI* ai = GET_PLAYERBOT_AI(bot))
                    ai->TellMaster(Acore::StringFormat("PvP gear sync: {} new piece(s) mirrored from you ({} PvP piece(s) seen){}.",
                                                       given, ownerEntries(owner).size(), rep));
            }
        };
        std::set<uint32> handled;
        for (auto const& [guid, p] : ObjectAccessor::GetPlayers())
        {
            if (!p || !p->IsInWorld() || (GET_PLAYERBOT_AI(p) && !IsSelfBot(p)))
                continue;
            PlayerbotMgr* mgr = GET_PLAYERBOT_MGR(p);
            if (!mgr)
                continue;
            for (auto it = mgr->GetPlayerBotsBegin(); it != mgr->GetPlayerBotsEnd(); ++it)
                if (CompanionOf(p, it->second))
                {
                    handled.insert(it->second->GetGUID().GetCounter());
                    handle(p, it->second);
                }
        }
        std::vector<std::pair<uint32, uint32>> forced;
        forced.assign(g_forced.begin(), g_forced.end());   // g_mx is held by the caller
        for (auto const& [botLow, ownerLow] : forced)
        {
            Player* bot = ObjectAccessor::FindPlayer(ObjectGuid::Create<HighGuid::Player>(botLow));
            Player* owner = ObjectAccessor::FindPlayer(ObjectGuid::Create<HighGuid::Player>(ownerLow));
            if (bot && owner && bot->IsInWorld() && !bot->IsBeingTeleported() && !handled.count(botLow))
                handle(owner, bot);
        }
        (void)all;
    }

    // ------------------------------------------------------------------------------------------------ hooks
    void OnGearSwap(Player* bot, PvpLoadout::Mode to)
    {
        if (!g_cfg.enable || !bot)
            return;
        std::lock_guard<std::mutex> l(g_mx);
        auto it = g_sets.find(bot->GetGUID().GetCounter());
        if (it == g_sets.end() || !it->second.loaded || !HasOverlay(it->second))
            return;
        ApplySet(bot, it->second, to, to == PvpLoadout::Mode::PvP ? "talent switch" : "talent switch back");
    }

    bool EquipLocked(Player* bot, Item* item)
    {
        if (!g_cfg.enable || !bot || !item)
            return false;
        std::lock_guard<std::mutex> l(g_mx);
        auto it = g_sets.find(bot->GetGUID().GetCounter());
        return it != g_sets.end() && it->second.mirrored.count(Low(item));
    }

    std::string StatusText(Player* bot)
    {
        auto it = g_sets.find(bot->GetGUID().GetCounter());
        if (it == g_sets.end() || !it->second.loaded)
            return "not loaded yet";
        BotSet const& s = it->second;
        std::string out = Acore::StringFormat("mode {}, {} mirrored entries, {} items;", PvpLoadout::ModeName(PvpLoadout::Current(bot)),
                                              s.done.size(), s.mirrored.size());
        for (uint8 i = 0; i < kSlots; ++i)
            if (s.pvp[i])
            {
                Item* it2 = ByGuid(bot, s.pvp[i]);
                Item* pve = ByGuid(bot, s.pve[i]);
                out += Acore::StringFormat(" {}: PvP {} / PvE {}{}", kSlotNames[i],
                                           s.pvp[i] == kEmpty ? "(empty)" : (it2 ? it2->GetTemplate()->Name1 : "?"),
                                           s.pve[i] == kEmpty ? "(empty)" : (pve ? pve->GetTemplate()->Name1 : "-"),
                                           i + 1 < kSlots ? ";" : "");
            }
        return out;
    }

    bool WhisperHook(Player* bot, std::string const& args, std::string& report)
    {
        if (!g_cfg.enable)
            return false;
        PlayerbotAI* ai = GET_PLAYERBOT_AI(bot);
        if (!ai || sRandomPlayerbotMgr.IsRandomBot(bot))
            return false;
        if (args.find("status") != std::string::npos)
        {
            std::lock_guard<std::mutex> l(g_mx);
            report = StatusText(bot);
            return true;
        }
        std::lock_guard<std::mutex> l(g_mx);
        g_sets[bot->GetGUID().GetCounter()].syncRequested = true;
        report = "PvP gear sync queued (a few seconds).";
        return true;
    }

    class PvpMirrorWorld : public WorldScript
    {
    public:
        PvpMirrorWorld() : WorldScript("BotTacticsPvpMirrorWorld", {WORLDHOOK_ON_AFTER_CONFIG_LOAD, WORLDHOOK_ON_STARTUP, WORLDHOOK_ON_UPDATE}) {}
        void OnAfterConfigLoad(bool) override { Load(); }
        void OnStartup() override
        {
            Load();
            EnsureTables();
            PvpLoadout::GearSwapHook() = &OnGearSwap;
            PlayerbotFactory::pvpGearHook = &WhisperHook;
            PlayerbotFactory::equipLockHook = &EquipLocked;
            LOG_INFO("module", "[PvpMirror] {} (minIlvl {} maxIlvl {})", g_cfg.enable ? "enabled" : "disabled", g_cfg.minIlvl, g_cfg.maxIlvl);
        }
        void OnUpdate(uint32 diff) override
        {
            if (!g_cfg.enable)
                return;
            g_timer += diff;
            if (g_timer < g_cfg.periodMs)
                return;
            g_timer = 0;
            std::lock_guard<std::mutex> l(g_mx);   // hooks run on map threads only between world ticks, but keep it safe
            Sweep(false);
        }
        static void Load()
        {
            std::string const p = "BotTactics.CompanionPvpMirror.";
            g_cfg.enable = sConfigMgr->GetOption<bool>(p + "Enable", false);
            g_cfg.minIlvl = sConfigMgr->GetOption<uint32>(p + "MinItemLevel", 130);
            g_cfg.maxIlvl = sConfigMgr->GetOption<uint32>(p + "MaxItemLevel", 213);
            g_cfg.periodMs = std::max<uint32>(500, sConfigMgr->GetOption<uint32>(p + "SweepMs", 3000));
            g_cfg.maxPerSweep = std::max<uint32>(1, sConfigMgr->GetOption<uint32>(p + "MaxPerSweep", 6));
            g_cfg.mail = sConfigMgr->GetOption<bool>(p + "MailWhenFull", true);
            g_cfg.log = sConfigMgr->GetOption<bool>(p + "Log", true);
        }
    };

    // ------------------------------------------------------------------------------------------------ GM commands
    bool HandleTest(ChatHandler* h, std::string ownerName, std::string botName)
    {
        Player* owner = ObjectAccessor::FindPlayerByName(ownerName);
        Player* bot = ObjectAccessor::FindPlayerByName(botName);
        if (!owner || !bot || !GET_PLAYERBOT_AI(bot))
        {
            h->SendSysMessage("owner or bot not found online");
            return true;
        }
        std::lock_guard<std::mutex> l(g_mx);
        g_forced[bot->GetGUID().GetCounter()] = owner->GetGUID().GetCounter();
        std::vector<uint32> entries;
        CollectOwner(owner, entries);
        std::string rep;
        uint32 n = MirrorBot(bot, entries, 200, &rep);
        h->SendSysMessage(Acore::StringFormat("{} <- {}: {} PvP piece(s) seen on the owner, {} mirrored.{}", botName, ownerName,
                                               entries.size(), n, rep));
        h->SendSysMessage(StatusText(bot));
        return true;
    }

    bool HandleGive(ChatHandler* h, std::string name, uint32 itemId)
    {
        Player* p = ObjectAccessor::FindPlayerByName(name);
        if (!p || !p->AddItem(itemId, 1))
        {
            h->SendSysMessage("not found / item not added");
            return true;
        }
        h->SendSysMessage("added (no equip)");
        return true;
    }

    // .bt pvpmirror setgear <bot> <slot> 0 (owner 2026-12-02: Pure's old Disc off-hand stayed in both sets next to a
    // two-handed staff, InventoryResult 13 on every pass): the slot is emptied in both sets and its overlay row dropped
    bool ClearSetSlot(ChatHandler* h, Player* bot, std::string const& slotArg)
    {
        uint8 slot = EQUIPMENT_SLOT_END;
        for (uint8 i = 0; i < kSlots; ++i)
            if (slotArg == kSlotNames[i] || slotArg == std::to_string(i))
                slot = i;
        if (slot >= kSlots)
        {
            h->SendSysMessage("slot not found");
            return true;
        }
        std::lock_guard<std::mutex> l(g_mx);
        uint32 const low = bot->GetGUID().GetCounter();
        BotSet& s = Load(low);
        s.pvp[slot] = 0;
        s.pve[slot] = 0;
        SaveSlot(low, s, slot);
        CharacterDatabase.Execute("DELETE FROM bt_pvpmirror WHERE bot = {} AND owner_entry >= {} AND owner_entry < {}", low,
                                  4000000000u + uint32(slot) * 1000000u, 4000000000u + uint32(slot + 1) * 1000000u);
        LOG_INFO("module", "[PvpMirror] {} setgear {} cleared", bot->GetName(), kSlotNames[slot]);
        h->SendSysMessage(Acore::StringFormat("{}: {} cleared in both sets", bot->GetName(), kSlotNames[slot]));
        return true;
    }

    // .bt pvpmirror delitem <bot> <itemId> (owner 2026-12-02: "delete them from the inventory" - Mia / Pure carried 174-232
    // trinkets): destroys every copy in the backpack and the bags, never a worn one, and drops it from both sets
    bool HandleDelItem(ChatHandler* h, std::string name, uint32 itemId)
    {
        Player* bot = ObjectAccessor::FindPlayerByName(name);
        if (!bot || !itemId)
        {
            h->SendSysMessage("bot not found");
            return true;
        }
        std::lock_guard<std::mutex> l(g_mx);
        uint32 const low = bot->GetGUID().GetCounter();
        BotSet& s = Load(low);
        std::vector<std::pair<uint8, uint8>> pos;
        for (uint8 i = INVENTORY_SLOT_ITEM_START; i < INVENTORY_SLOT_ITEM_END; ++i)
            if (Item* x = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, i))
                if (x->GetEntry() == itemId)
                    pos.emplace_back(uint8(INVENTORY_SLOT_BAG_0), i);
        for (uint8 b = INVENTORY_SLOT_BAG_START; b < INVENTORY_SLOT_BAG_END; ++b)
            if (Bag* bag = bot->GetBagByPos(b))
                for (uint32 j = 0; j < bag->GetBagSize(); ++j)
                    if (Item* x = bag->GetItemByPos(uint8(j)))
                        if (x->GetEntry() == itemId)
                            pos.emplace_back(b, uint8(j));
        uint32 n = 0;
        for (auto const& bp : pos)
        {
            Item* x = bot->GetItemByPos(bp.first, bp.second);
            if (!x || x->IsEquipped())
                continue;
            uint32 const xl = Low(x);
            for (uint8 k = 0; k < kSlots; ++k)
                if (s.pvp[k] == xl || s.pve[k] == xl)
                {
                    if (s.pvp[k] == xl)
                        s.pvp[k] = 0;
                    if (s.pve[k] == xl)
                        s.pve[k] = 0;
                    SaveSlot(low, s, k);
                }
            s.mirrored.erase(xl);
            CharacterDatabase.Execute("DELETE FROM bt_pvpmirror WHERE bot = {} AND item_guid = {}", low, xl);
            bot->DestroyItem(bp.first, bp.second, true);
            ++n;
        }
        LOG_INFO("module", "[PvpMirror] {} delitem {} {}: {} destroyed", bot->GetName(), itemId, ItemName(itemId), n);
        h->SendSysMessage(Acore::StringFormat("{}: {} x{} destroyed (worn copies kept)", bot->GetName(), ItemName(itemId), n));
        return true;
    }

    // .bt pvpmirror setpvp <bot> <slot name | 0-18> <itemId>: puts that item (adopted from the bags, else created) into the
    // bot's PvP set slot and wears it when the bot is in PvP mode (owner 2026-12-02: hand-picked BiS sets; the whisper
    // "e <item>" still runs the bot's own score and refused). No item level cap: the GM picks the item.
    bool SetGear(ChatHandler* h, std::string const& name, std::string const& slotArg, uint32 itemId, bool both)
    {
        Player* bot = ObjectAccessor::FindPlayerByName(name);
        ItemTemplate const* p = itemId ? sObjectMgr->GetItemTemplate(itemId) : nullptr;
        if (bot && !itemId)
            return ClearSetSlot(h, bot, slotArg);
        if (!bot || !p)
        {
            h->SendSysMessage("bot / item not found");
            return true;
        }
        uint8 slot = EQUIPMENT_SLOT_END;
        for (uint8 i = 0; i < kSlots; ++i)
            if (slotArg == kSlotNames[i] || slotArg == std::to_string(i))
                slot = i;
        if (slot >= kSlots)
        {
            h->SendSysMessage("slot: head neck shoulders body chest waist legs feet wrists hands finger1 finger2 trinket1 "
                              "trinket2 back mainhand offhand ranged tabard, or 0-18");
            return true;
        }
        std::lock_guard<std::mutex> l(g_mx);
        BotSet& s = Load(bot->GetGUID().GetCounter());
        Item* it = nullptr;
        // adopt a copy the bot already has: in the bags, or worn in this very slot
        for (uint8 i = EQUIPMENT_SLOT_START; i < INVENTORY_SLOT_ITEM_END && !it; ++i)
            if (Item* x = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, i))
                if (x->GetEntry() == itemId && (i >= INVENTORY_SLOT_ITEM_START || i == slot))
                    it = x;
        if (!it)
            if (Item* x = bot->GetItemByEntry(itemId))
                if (!x->IsEquipped())
                    it = x;
        bool mailed = false;
        if (!it)
            it = Create(bot, s, itemId, mailed, "gm setpvp");
        if (!it)
        {
            h->SendSysMessage(mailed ? "bags full: item mailed, not set" : "item could not be created");
            return true;
        }
        SetOverlay(bot, s, slot, it, itemId, both ? "gm setgear" : "gm setpvp");
        if (both)
        {
            // the same piece is the PvE set's too: worn in both modes (the PvE piece it replaces stays in the bags)
            s.pve[slot] = Low(it);
            SaveSlot(bot->GetGUID().GetCounter(), s, slot);
            if (PvpLoadout::Current(bot) != PvpLoadout::Mode::PvP)
            {
                if (slot == EQUIPMENT_SLOT_MAINHAND)
                    ClearOffhandForTwoHand(bot, it);
                Equip(bot, it, slot);
            }
        }
        Item* worn = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
        h->SendSysMessage(Acore::StringFormat("{}: {} = {} in the {} ({}; mode {})", bot->GetName(), kSlotNames[slot],
                                              ItemName(itemId), both ? "PvP and PvE sets" : "PvP set",
                                              worn == it ? "worn" : "not worn yet",
                                              PvpLoadout::ModeName(PvpLoadout::Current(bot))));
        LOG_INFO("module", "[PvpMirror] {} {} {} = {} ({})", bot->GetName(), both ? "setgear" : "setpvp", kSlotNames[slot],
                 ItemName(itemId), worn == it ? "worn" : "not worn yet");
        return true;
    }

    bool HandleSetPvp(ChatHandler* h, std::string name, std::string slotArg, uint32 itemId)
    {
        return SetGear(h, name, slotArg, itemId, false);
    }

    // .bt pvpmirror setgear <bot> <slot> <itemId>: like setpvp, and the piece is also the PvE set's (worn in both modes)
    bool HandleSetGear(ChatHandler* h, std::string name, std::string slotArg, uint32 itemId)
    {
        return SetGear(h, name, slotArg, itemId, true);
    }

    bool HandleSwap(ChatHandler* h, std::string name, std::string mode)
    {
        Player* bot = ObjectAccessor::FindPlayerByName(name);
        if (!bot)
        {
            h->SendSysMessage("bot not found");
            return true;
        }
        std::lock_guard<std::mutex> l(g_mx);
        BotSet& s = Load(bot->GetGUID().GetCounter());
        uint32 n = ApplySet(bot, s, mode == "pvp" ? PvpLoadout::Mode::PvP : PvpLoadout::Mode::PvE, "gm");
        h->SendSysMessage(Acore::StringFormat("{} slots changed (gear only, talents untouched)", n));
        return true;
    }

    bool HandleReset(ChatHandler* h, std::string name)
    {
        Player* bot = ObjectAccessor::FindPlayerByName(name);
        if (!bot)
        {
            h->SendSysMessage("bot not found");
            return true;
        }
        std::lock_guard<std::mutex> l(g_mx);
        uint32 low = bot->GetGUID().GetCounter();
        g_sets.erase(low);
        CharacterDatabase.Execute("DELETE FROM bt_pvpmirror WHERE bot = {}", low);
        CharacterDatabase.Execute("DELETE FROM bt_pvpsets WHERE bot = {}", low);
        h->SendSysMessage("mirror memory cleared (items stay in the bags)");
        return true;
    }

    bool HandleStatus(ChatHandler* h, Optional<std::string> name)
    {
        if (name)
            if (Player* bot = ObjectAccessor::FindPlayerByName(*name))
            {
                std::lock_guard<std::mutex> l(g_mx);
                h->SendSysMessage(StatusText(bot));
                return true;
            }
        std::lock_guard<std::mutex> l(g_mx);
        h->SendSysMessage(Acore::StringFormat("PvpMirror: {} | {} bots tracked, {} forced pairs", g_cfg.enable ? "ON" : "OFF",
                                               g_sets.size(), g_forced.size()));
        return true;
    }
}

ChatCommandTable BotTacticsPvpMirrorTable()
{
    return {
        {"test", HandleTest, SEC_ADMINISTRATOR, Console::Yes},
        {"give", HandleGive, SEC_ADMINISTRATOR, Console::Yes},
        {"setpvp", HandleSetPvp, SEC_ADMINISTRATOR, Console::Yes},
        {"setgear", HandleSetGear, SEC_ADMINISTRATOR, Console::Yes},
        {"delitem", HandleDelItem, SEC_ADMINISTRATOR, Console::Yes},
        {"swap", HandleSwap, SEC_ADMINISTRATOR, Console::Yes},
        {"reset", HandleReset, SEC_ADMINISTRATOR, Console::Yes},
        {"status", HandleStatus, SEC_GAMEMASTER, Console::Yes},
    };
}

void AddSC_bot_tactics_pvpmirror()
{
    new PvpMirrorWorld();
}
