/*
 * mod-bot-tactics - `.myenchant [pve|pvp] [force]` : enchants and gems the invoking player's OWN equipped gear the way the
 * companion bots get it (owner request 2026-11-19). Acts on the caller only.
 *
 *   .myenchant                fill EMPTY enchant slots / EMPTY sockets with the PvE choices, keep everything that is on the gear
 *   .myenchant pvp            same with the PvP (resilience) choices
 *   .myenchant [pve|pvp] force  replace existing enchants / gems with the choices as well
 *   .myenchant check          print the choice table resolved against this server's DBC (nothing is changed) + meta gem state
 *
 * ROGUE: table driven from four retail guides (refs in E:\WoW\build\refs\rogue): Warcraft Tavern "PvE Assassination Rogue Gems,
 * Enchants & Consumables", Icy Veins "Assassination Rogue Enchants and Consumables", Warcraft Tavern "PVP Mutilate Rogue Guide",
 * Icy Veins "Subtlety Rogue PvP Gear Guide". Every entry is an enchant SPELL id (PvP order: the owner's PvP Mutilate guide 2026-12-02 = tag OG: Swordguard / Powerful Stats / Hyperspeed / Earthen Leg Armor / Nitro first; Mystic King's Amber yellow, Nightmare Tear blue) (resolved to the enchant through the spell's
 * ENCHANT_ITEM effect); profession-only enchants / extra sockets are used only when the character really has the profession.
 * Other classes: PlayerbotFactory::ApplyEnchantAndGemsNew (the stat-weight picker the companions use), keepExisting = !force.
 *
 * Gems are placed exactly like WorldSession::HandleSocketOpcode does (meta toggling, socket bonus), so stats / meta state stay
 * consistent; the extra prismatic sockets (belt buckle, Blacksmithing bracer / gloves) use the same prismatic enchant slot the
 * core spells use. A meta gem that does not activate is reported (requirement text from SpellItemEnchantmentCondition.dbc).
 *
 * Switch: BotTactics.SelfEnchant.Enable (1); BotTactics.SelfEnchant.MinSecurity (0 = every account).
 */
#include "BotTactics.h"

#include "Chat.h"
#include "CommandScript.h"
#include "Config.h"
#include "DBCStores.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "StringFormat.h"
#include "WorldSession.h"

#include "AiFactory.h"
#include "PlayerbotAI.h"
#include "PlayerbotAIConfig.h"
#include "PlayerbotFactory.h"
#include "Playerbots.h"

#include <atomic>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

using namespace Acore::ChatCommands;

namespace
{
    std::atomic<bool> g_enable{true};
    std::atomic<uint32> g_minSec{0};

    char const* const kSlotNames[EQUIPMENT_SLOT_END] = {"Head",    "Neck",     "Shoulders", "Body",     "Chest",   "Waist",
                                                         "Legs",    "Feet",     "Wrists",    "Hands",    "Ring 1",  "Ring 2",
                                                         "Trinket 1", "Trinket 2", "Back",    "Main hand", "Off hand", "Ranged",
                                                         "Tabard"};

    constexpr uint32 kSocketColorMeta = 1, kSocketColorRed = 2, kSocketColorYellow = 4, kSocketColorBlue = 8;

    // Profession ids (SkillLine): only used for the "has the profession" test of profession-only choices.
    constexpr uint32 SK_ENCHANTING = 333, SK_LEATHERWORKING = 165, SK_ENGINEERING = 202, SK_BLACKSMITHING = 164,
                     SK_INSCRIPTION = 773, SK_TAILORING = 197;

    // ------------------------------------------------------------------------------------------------------------------
    // The rogue tables. A choice = an enchant spell (the guide cites the spell or the scroll/item that casts it; the item's
    // own spell is the same id), plus the profession it needs (0 = none) and the skill value.
    // ------------------------------------------------------------------------------------------------------------------
    struct Choice
    {
        uint32 spell;
        uint32 skill;
        uint32 skillValue;
        char const* source;   // guide tag, for `.myenchant check`
    };

    // source tags: TP = Warcraft Tavern PvE Assassination gems/enchants, IP = Icy Veins Assassination enchants,
    //              TV = Warcraft Tavern PVP Mutilate guide, IV = Icy Veins Subtlety PvP gear guide
    using ChoiceList = std::vector<Choice>;

    struct SlotTable
    {
        uint8 slot;
        ChoiceList pve;
        ChoiceList pvp;
    };

    std::vector<SlotTable> const& RogueEnchants()
    {
        static std::vector<SlotTable> const t = {
            // Head: Arcanum of Torment (TP, IP); PvP Arcanum of Triumph first (TV, IV) - Torment as the other option.
            {EQUIPMENT_SLOT_HEAD, {{59954, 0, 0, "TP,IP"}, {59777, 0, 0, "TP fallback"}}, {{59777, 0, 0, "TV,IV"}, {59954, 0, 0, "TV"}}},
            // Shoulders: Master's Inscription of the Axe (Inscription) / Greater Inscription of the Axe (TP, IP); PvP Inscription of Triumph (TV, IV).
            {EQUIPMENT_SLOT_SHOULDERS,
             {{61117, SK_INSCRIPTION, 450, "TP,IP"}, {59934, 0, 0, "TP,IP"}, {59771, 0, 0, "TP fallback"}},
             {{59771, 0, 0, "TV,IV"}, {59934, 0, 0, "TV"}}},
            // Back: Major Agility (IP best open choice, TP alternative; TV first choice); PvE alt Greater Speed (TP); PvP alt Shadow Armor (TV, IV).
            {EQUIPMENT_SLOT_BACK, {{60663, 0, 0, "IP,TP,TV"}, {47898, 0, 0, "TP"}}, {{55777, SK_TAILORING, 400, "OG"}, {60663, 0, 0, "TV"}, {44631, 0, 0, "TV,IV"}}},
            // Chest: Powerful Stats (TP, IP, TV); PvP Exceptional Resilience (IV, TV option).
            {EQUIPMENT_SLOT_CHEST, {{60692, 0, 0, "TP,IP,TV"}}, {{60692, 0, 0, "OG,TV"}, {44588, 0, 0, "IV,TV"}}},
            // Wrists: Fur Lining - Attack Power (Leatherworking) / Greater Assault (all four guides).
            {EQUIPMENT_SLOT_WRISTS,
             {{57683, SK_LEATHERWORKING, 400, "TP,IP"}, {44575, 0, 0, "TP,IP,TV,IV"}},
             {{57683, SK_LEATHERWORKING, 400, "TP,IP"}, {44575, 0, 0, "TV,IV"}}},
            // Hands: Hyperspeed Accelerators (Engineering) / Crusher (TP, IP, TV, IV).
            {EQUIPMENT_SLOT_HANDS,
             {{54999, SK_ENGINEERING, 400, "TP,IP"}, {60668, 0, 0, "TP,IP"}},
             {{54999, SK_ENGINEERING, 400, "OG"}, {60668, 0, 0, "TV,IV"}}},
            // Legs: Icescale Leg Armor (TP, IP, TV), cheaper Nerubian Leg Armor.
            {EQUIPMENT_SLOT_LEGS, {{60582, 0, 0, "TP,IP"}, {50902, 0, 0, "TP,IP cheap"}}, {{62447, 0, 0, "OG"}, {60582, 0, 0, "TV"}, {50902, 0, 0, "cheap"}}},
            // Feet: Nitro Boosts (Engineering) / Greater Assault (TP, TV); PvP Tuskarr's Vitality (TV, IV).
            {EQUIPMENT_SLOT_FEET,
             {{55016, SK_ENGINEERING, 400, "TP,IP"}, {60763, 0, 0, "TP"}, {60623, 0, 0, "IP"}},
             {{55016, SK_ENGINEERING, 405, "OG"}, {47901, 0, 0, "TV,IV"}, {60763, 0, 0, "TV"}}},
            // Rings: Enchant Ring - Assault (Enchanting only, all guides).
            {EQUIPMENT_SLOT_FINGER1, {{44645, SK_ENCHANTING, 360, "TP,IP,IV"}}, {{44645, SK_ENCHANTING, 360, "TV,IV"}}},
            {EQUIPMENT_SLOT_FINGER2, {{44645, SK_ENCHANTING, 360, "TP,IP,IV"}}, {{44645, SK_ENCHANTING, 360, "TV,IV"}}},
            // Weapons: Berserking on both melee weapons (TP, IP, TV, IV); Mongoose as the cheaper PvE alternative (IP);
            // PvP off hand: Titanium Weapon Chain (TV, IV).
            {EQUIPMENT_SLOT_MAINHAND, {{59621, 0, 0, "TP,IP"}, {27984, 0, 0, "IP cheap"}}, {{59621, 0, 0, "TV,IV"}, {27984, 0, 0, "cheap"}}},
            {EQUIPMENT_SLOT_OFFHAND, {{59621, 0, 0, "TP,IP"}, {27984, 0, 0, "IP cheap"}}, {{55836, 0, 0, "TV,IV"}, {59621, 0, 0, "TV"}}},
            // Ranged: Sun Scope (IP); only fits guns / bows / crossbows.
            {EQUIPMENT_SLOT_RANGED, {{55076, 0, 0, "IP"}}, {{55076, 0, 0, "IP"}}},
        };
        return t;
    }

    // Extra prismatic sockets (the enchant goes into PRISMATIC_ENCHANTMENT_SLOT, the gem into the first colourless socket).
    // Belt: Eternal Belt Buckle (all guides). Bracers / gloves: Blacksmithing only (TP).
    struct SocketAdd
    {
        uint8 slot;
        Choice c;
        uint32 fallbackEnchant;
    };
    std::vector<SocketAdd> const& RogueSocketAdds()
    {
        static std::vector<SocketAdd> const t = {
            {EQUIPMENT_SLOT_WAIST, {55655, 0, 0, "TP,IP,TV,IV"}, 3729},
            {EQUIPMENT_SLOT_WRISTS, {55628, SK_BLACKSMITHING, 400, "TP"}, 3717},
            {EQUIPMENT_SLOT_HANDS, {55641, SK_BLACKSMITHING, 400, "TP"}, 3723},
        };
        return t;
    }

    // Gems (item ids). Meta: Relentless Earthsiege Diamond (all), Thundering Skyflare as the IP alternative.
    constexpr uint32 GEM_META = 41398, GEM_META_ALT = 41400;
    constexpr uint32 GEM_TEAR = 42702;                       // Enchanted Tear (counts as red+yellow+blue); Nightmare Tear 49110 is ToC-era (Phase 3)
    constexpr uint32 GEM_RED = 40114, GEM_RED_RARE = 39999;  // Bright Cardinal / Scarlet Ruby (AP)
    constexpr uint32 GEM_RED_EXP = 40118, GEM_RED_EXP_RARE = 40003;   // Precise ... Ruby (expertise)
    constexpr uint32 GEM_YELLOW_HIT = 40157, GEM_YELLOW_HIT_RARE = 40053;  // Pristine Ametrine / Monarch Topaz (AP + hit)
    constexpr uint32 GEM_PVP_RIGID = 40125, GEM_PVP_MYSTIC = 40127;        // Rigid (hit) / Mystic (resilience) King's Amber
    constexpr uint32 GEM_BLUE_FIX = 40136;                                 // Balanced Dreadstone (blue/purple, only used to fix a meta requirement)
    constexpr uint32 GEM_NIGHTMARE = 49110;   // Nightmare Tear (counts as every colour): owner PvP guide 2026-12-02, blue sockets in PvP

    // ------------------------------------------------------------------------------------------------------------------
    uint32 ItemEnchantId(uint32 gemItem, uint32* colorOut = nullptr)
    {
        ItemTemplate const* t = sObjectMgr->GetItemTemplate(gemItem);
        if (!t)
            return 0;
        GemPropertiesEntry const* gp = sGemPropertiesStore.LookupEntry(t->GemProperties);
        if (!gp)
            return 0;
        if (colorOut)
            *colorOut = gp->color;
        return gp->spellitemenchantement;
    }

    std::string EnchText(uint32 id)
    {
        SpellItemEnchantmentEntry const* e = sSpellItemEnchantmentStore.LookupEntry(id);
        return e && e->description[0] && e->description[0][0] ? e->description[0] : std::to_string(id);
    }

    std::string GemName(uint32 enchantId)
    {
        SpellItemEnchantmentEntry const* e = sSpellItemEnchantmentStore.LookupEntry(enchantId);
        if (e && e->GemID)
            if (ItemTemplate const* t = sObjectMgr->GetItemTemplate(e->GemID))
                return Acore::StringFormat("{} ({})", t->Name1, EnchText(enchantId));
        return EnchText(enchantId);
    }

    // spell -> {enchant id, effect} (perm-slot enchant or prismatic)
    struct Resolved
    {
        uint32 enchant = 0;
        bool prismatic = false;
        SpellInfo const* spell = nullptr;
    };
    Resolved Resolve(uint32 spellId)
    {
        static std::unordered_map<uint32, Resolved> cache;
        auto it = cache.find(spellId);
        if (it != cache.end())
            return it->second;
        Resolved r;
        if (SpellInfo const* si = sSpellMgr->GetSpellInfo(spellId))
        {
            r.spell = si;
            for (uint8 j = 0; j < MAX_SPELL_EFFECTS; ++j)
            {
                uint32 const eff = si->Effects[j].Effect;
                if (eff == SPELL_EFFECT_ENCHANT_ITEM && si->Effects[j].MiscValue)
                {
                    r.enchant = si->Effects[j].MiscValue;
                    break;
                }
                if (eff == SPELL_EFFECT_ENCHANT_ITEM_PRISMATIC && si->Effects[j].MiscValue)
                {
                    r.enchant = si->Effects[j].MiscValue;
                    r.prismatic = true;
                    break;
                }
            }
        }
        cache[spellId] = r;
        return r;
    }

    bool HasProf(Player* p, uint32 skill, uint32 value)
    {
        return !skill || (p->HasSkill(skill) && p->GetSkillValue(skill) >= value);
    }

    // May this choice be put on `item` by `p`? (skill, level, item type)
    bool Usable(Player* p, Item* item, Choice const& c, Resolved const& r)
    {
        if (!r.enchant || !r.spell)
            return false;
        SpellItemEnchantmentEntry const* e = sSpellItemEnchantmentStore.LookupEntry(r.enchant);
        if (!e)
            return false;
        if (!HasProf(p, c.skill, c.skillValue))
            return false;
        if (e->requiredSkill && (!p->HasSkill(e->requiredSkill) || p->GetSkillValue(e->requiredSkill) < e->requiredSkillValue))
            return false;
        if (e->requiredLevel > p->GetLevel() || r.spell->BaseLevel > p->GetLevel())
            return false;
        if (!r.prismatic && e->slot > 1)   // DBC flags: 0 and 1 both are permanent enchants (head/legs/shoulder kits carry flag 1)
            return false;
        return item->IsFitToSpellRequirements(r.spell);
    }

    // ------------------------------------------------------------------------------------------------------------------
    // Meta gem requirement text / state
    // ------------------------------------------------------------------------------------------------------------------
    char const* ColorName(uint8 c)
    {
        switch (c)
        {
            case 1: return "Meta";
            case 2: return "Red";
            case 3: return "Yellow";
            case 4: return "Blue";
        }
        return "?";
    }

    void CountGems(Player* p, uint32 out[4])
    {
        out[0] = out[1] = out[2] = out[3] = 0;
        for (uint8 s = EQUIPMENT_SLOT_START; s < EQUIPMENT_SLOT_END; ++s)
        {
            Item* it = p->GetItemByPos(INVENTORY_SLOT_BAG_0, s);
            if (!it || it->IsBroken() || !it->HasSocket())
                continue;
            for (uint32 es = SOCK_ENCHANTMENT_SLOT; es <= PRISMATIC_ENCHANTMENT_SLOT; ++es)
            {
                if (es == BONUS_ENCHANTMENT_SLOT)
                    continue;
                SpellItemEnchantmentEntry const* e = sSpellItemEnchantmentStore.LookupEntry(it->GetEnchantmentId(EnchantmentSlot(es)));
                if (!e || !e->GemID)
                    continue;
                ItemTemplate const* gt = sObjectMgr->GetItemTemplate(e->GemID);
                GemPropertiesEntry const* gp = gt ? sGemPropertiesStore.LookupEntry(gt->GemProperties) : nullptr;
                if (!gp)
                    continue;
                for (uint8 b = 0; b < 4; ++b)
                    if (gp->color & (1u << b))
                        ++out[b];
            }
        }
    }

    std::string ConditionText(uint32 cond)
    {
        SpellItemEnchantmentConditionEntry const* c = sSpellItemEnchantmentConditionStore.LookupEntry(cond);
        if (!c)
            return "no requirement";
        std::string s;
        for (uint8 i = 0; i < 5; ++i)
        {
            if (!c->Color[i])
                continue;
            if (!s.empty())
                s += ", ";
            char const* cmp = c->Comparator[i] == 2 ? "fewer" : c->Comparator[i] == 3 ? "more" : "at least";
            if (c->CompareColor[i])
                s += Acore::StringFormat("{} {} gems than {} gems", cmp[0] == 'a' ? "at least as many" : cmp, ColorName(c->Color[i]),
                                         ColorName(c->CompareColor[i]));
            else if (c->Comparator[i] == 5)
                s += Acore::StringFormat("at least {} {}", c->Value[i], ColorName(c->Color[i]));
            else
                s += Acore::StringFormat("{} than {} {}", cmp, c->Value[i], ColorName(c->Color[i]));
        }
        return s.empty() ? "no requirement" : s;
    }

    // Lists every meta gem on the gear; returns the number of inactive ones.
    uint32 MetaReport(Player* p, std::vector<std::string>& out, bool* anyMeta = nullptr)
    {
        uint32 bad = 0;
        uint32 cnt[4];
        CountGems(p, cnt);
        for (uint8 s = EQUIPMENT_SLOT_START; s < EQUIPMENT_SLOT_END; ++s)
        {
            Item* it = p->GetItemByPos(INVENTORY_SLOT_BAG_0, s);
            if (!it)
                continue;
            for (uint32 es = SOCK_ENCHANTMENT_SLOT; es < SOCK_ENCHANTMENT_SLOT + MAX_GEM_SOCKETS; ++es)
            {
                SpellItemEnchantmentEntry const* e = sSpellItemEnchantmentStore.LookupEntry(it->GetEnchantmentId(EnchantmentSlot(es)));
                if (!e || !e->EnchantmentCondition)
                    continue;
                if (anyMeta)
                    *anyMeta = true;
                bool const ok = p->EnchantmentFitsRequirements(e->EnchantmentCondition, -1);
                std::string const name = e->GemID && sObjectMgr->GetItemTemplate(e->GemID) ? sObjectMgr->GetItemTemplate(e->GemID)->Name1 : "meta gem";
                if (ok)
                    out.push_back(Acore::StringFormat("Meta gem {}: ACTIVE (needs {}; you have R{} Y{} B{}).", name,
                                                       ConditionText(e->EnchantmentCondition), cnt[1], cnt[2], cnt[3]));
                else
                {
                    ++bad;
                    out.push_back(Acore::StringFormat("WARNING: meta gem {} is NOT active - needs {}; you have Red {}, Yellow {}, Blue {}.", name,
                                                       ConditionText(e->EnchantmentCondition), cnt[1], cnt[2], cnt[3]));
                }
            }
        }
        return bad;
    }

    // Which colour(s) a meta condition still lacks (bit mask 2/4/8), 0 = satisfied or nothing sensible to add.
    uint32 MissingColors(Player* p, uint32 cond)
    {
        SpellItemEnchantmentConditionEntry const* c = sSpellItemEnchantmentConditionStore.LookupEntry(cond);
        if (!c || p->EnchantmentFitsRequirements(cond, -1))
            return 0;
        uint32 cnt[4];
        CountGems(p, cnt);
        uint32 mask = 0;
        for (uint8 i = 0; i < 5; ++i)
        {
            if (!c->Color[i] || c->Color[i] < 2)
                continue;
            if (c->Comparator[i] != 5 && c->Comparator[i] != 3)
                continue;
            uint32 const have = cnt[c->Color[i] - 1];
            uint32 const need = c->CompareColor[i] ? cnt[c->CompareColor[i] - 1] + (c->Comparator[i] == 3 ? 1 : 0) : c->Value[i];
            if (have < need)
                mask |= 1u << (c->Color[i] - 1);
        }
        return mask;
    }

    // ------------------------------------------------------------------------------------------------------------------
    // Applying
    // ------------------------------------------------------------------------------------------------------------------
    void SetPerm(Player* p, Item* item, EnchantmentSlot slot, uint32 id)
    {
        p->ApplyEnchantment(item, slot, false);
        item->SetEnchantment(slot, id, 0, 0, p->GetGUID());
        p->ApplyEnchantment(item, slot, true);
    }

    // Same sequence as WorldSession::HandleSocketOpcode, for one socket (socketIndex 0..2).
    void SetGem(Player* p, Item* item, uint8 socketIndex, uint32 gemEnchant)
    {
        uint8 const slot = item->IsEquipped() ? item->GetSlot() : uint8(NULL_SLOT);
        bool const bonusBefore = item->GemsFitSockets();
        p->ToggleMetaGemsActive(slot, false);
        for (uint32 es = SOCK_ENCHANTMENT_SLOT; es < SOCK_ENCHANTMENT_SLOT + MAX_GEM_SOCKETS; ++es)
            p->ApplyEnchantment(item, EnchantmentSlot(es), false);
        item->SetEnchantment(EnchantmentSlot(SOCK_ENCHANTMENT_SLOT + socketIndex), gemEnchant, 0, 0, p->GetGUID());
        for (uint32 es = SOCK_ENCHANTMENT_SLOT; es < SOCK_ENCHANTMENT_SLOT + MAX_GEM_SOCKETS; ++es)
            p->ApplyEnchantment(item, EnchantmentSlot(es), true);
        bool const bonusAfter = item->GemsFitSockets();
        if (bonusBefore ^ bonusAfter)
        {
            p->ApplyEnchantment(item, BONUS_ENCHANTMENT_SLOT, false);
            item->SetEnchantment(BONUS_ENCHANTMENT_SLOT, bonusAfter ? item->GetTemplate()->socketBonus : 0, 0, 0, p->GetGUID());
            p->ApplyEnchantment(item, BONUS_ENCHANTMENT_SLOT, true);
        }
        p->ToggleMetaGemsActive(slot, true);
    }

    struct Sock
    {
        Item* item;
        uint8 slot;
        uint8 idx;
        uint32 color;      // socket colour mask (0 = prismatic)
        uint32 cur;        // current gem enchant (0 = empty)
    };

    bool IsTear(uint32 gemEnchant)
    {
        SpellItemEnchantmentEntry const* e = sSpellItemEnchantmentStore.LookupEntry(gemEnchant);
        return e && (e->GemID == GEM_TEAR || e->GemID == 49110);
    }

    bool TearEquipped(Player* p, Sock const* except)
    {
        for (uint8 s = EQUIPMENT_SLOT_START; s < EQUIPMENT_SLOT_END; ++s)
        {
            Item* it = p->GetItemByPos(INVENTORY_SLOT_BAG_0, s);
            if (!it)
                continue;
            for (uint8 i = 0; i < MAX_GEM_SOCKETS; ++i)
            {
                if (except && except->item == it && except->idx == i)
                    continue;
                if (IsTear(it->GetEnchantmentId(EnchantmentSlot(SOCK_ENCHANTMENT_SLOT + i))))
                    return true;
            }
        }
        return false;
    }

    uint32 FirstExisting(std::initializer_list<uint32> items, uint32* colorOut = nullptr)
    {
        for (uint32 i : items)
            if (uint32 e = ItemEnchantId(i, colorOut))
                return e;
        return 0;
    }

    void Add(std::vector<std::string>& v, std::string s) { v.push_back(std::move(s)); }

    bool PlayerCanUseGem(uint32) { return true; }

    void RunRogue(Player* p, bool pvp, bool force, std::vector<std::string>& out)
    {
        uint32 nEnch = 0, nGem = 0, nSock = 0;

        // ---- 1. enchants + extra sockets, slot by slot ----
        for (SlotTable const& st : RogueEnchants())
        {
            Item* item = p->GetItemByPos(INVENTORY_SLOT_BAG_0, st.slot);
            if (!item)
                continue;
            if (st.slot == EQUIPMENT_SLOT_RANGED && item->GetTemplate()->SubClass == ITEM_SUBCLASS_WEAPON_THROWN)
                continue;
            uint32 const cur = item->GetEnchantmentId(PERM_ENCHANTMENT_SLOT);
            if (cur && !force)
            {
                Add(out, Acore::StringFormat("{}: kept {}", kSlotNames[st.slot], EnchText(cur)));
                continue;
            }
            ChoiceList const& list = pvp ? st.pvp : st.pve;
            bool done = false;
            for (Choice const& c : list)
            {
                Resolved const r = Resolve(c.spell);
                if (r.prismatic || !Usable(p, item, c, r))
                    continue;
                if (r.enchant == cur)
                {
                    Add(out, Acore::StringFormat("{}: already {}", kSlotNames[st.slot], EnchText(cur)));
                    done = true;
                    break;
                }
                SetPerm(p, item, PERM_ENCHANTMENT_SLOT, r.enchant);
                ++nEnch;
                Add(out, Acore::StringFormat("{}: {}{}", kSlotNames[st.slot], EnchText(r.enchant),
                                              cur ? Acore::StringFormat(" (was {})", EnchText(cur)) : std::string()));
                done = true;
                break;
            }
            if (!done)
                Add(out, Acore::StringFormat("{}: {}", kSlotNames[st.slot], cur ? "kept " + EnchText(cur) : "no usable choice (profession / level / item type)"));
        }

        for (SocketAdd const& sa : RogueSocketAdds())
        {
            Item* item = p->GetItemByPos(INVENTORY_SLOT_BAG_0, sa.slot);
            if (!item || item->GetEnchantmentId(PRISMATIC_ENCHANTMENT_SLOT))
                continue;
            if (!HasProf(p, sa.c.skill, sa.c.skillValue) || p->GetLevel() < 70)
                continue;
            if (item->GetTemplate()->Socket[MAX_GEM_SOCKETS - 1].Color)
                continue;   // all three sockets are real ones already
            Resolved r = Resolve(sa.c.spell);
            uint32 const ench = r.prismatic && r.enchant ? r.enchant : sa.fallbackEnchant;
            SpellItemEnchantmentEntry const* e = sSpellItemEnchantmentStore.LookupEntry(ench);
            if (!e || (e->requiredSkill && (!p->HasSkill(e->requiredSkill) || p->GetSkillValue(e->requiredSkill) < e->requiredSkillValue)))
                continue;
            SetPerm(p, item, PRISMATIC_ENCHANTMENT_SLOT, ench);
            ++nSock;
            Add(out, Acore::StringFormat("{}: extra socket added ({})", kSlotNames[sa.slot], EnchText(ench)));
        }

        // ---- 2. gems ----
        std::vector<Sock> socks;
        for (uint8 s = EQUIPMENT_SLOT_START; s < EQUIPMENT_SLOT_END; ++s)
        {
            Item* item = p->GetItemByPos(INVENTORY_SLOT_BAG_0, s);
            if (!item || s == EQUIPMENT_SLOT_BODY || s == EQUIPMENT_SLOT_TABARD || !item->HasSocket())
                continue;
            uint8 firstPrismatic = 0;
            while (firstPrismatic < MAX_GEM_SOCKETS && item->GetTemplate()->Socket[firstPrismatic].Color)
                ++firstPrismatic;
            bool const hasPrismatic = item->GetEnchantmentId(PRISMATIC_ENCHANTMENT_SLOT) != 0;
            for (uint8 i = 0; i < MAX_GEM_SOCKETS; ++i)
            {
                uint32 const col = item->GetTemplate()->Socket[i].Color;
                if (!col && !(hasPrismatic && i == firstPrismatic))
                    continue;
                socks.push_back({item, s, i, col, item->GetEnchantmentId(EnchantmentSlot(SOCK_ENCHANTMENT_SLOT + i))});
            }
        }

        auto place = [&](Sock& sk, uint32 gemEnchant, char const* why)
        {
            if (!gemEnchant || gemEnchant == sk.cur)
                return;
            SetGem(p, sk.item, sk.idx, gemEnchant);
            ++nGem;
            Add(out, Acore::StringFormat("{} socket {}{}: {}{}{}", kSlotNames[sk.slot], uint32(sk.idx) + 1, sk.color ? "" : " (extra)",
                                          GemName(gemEnchant), sk.cur ? Acore::StringFormat(" (was {})", EnchText(sk.cur)) : std::string(), why));
            sk.cur = gemEnchant;
        };
        auto todo = [&](Sock const& sk) { return force || !sk.cur; };

        // 2a. meta socket
        uint32 metaCond = 0;
        for (Sock& sk : socks)
            if (sk.color == kSocketColorMeta)
            {
                if (todo(sk))
                    place(sk, FirstExisting({GEM_META, GEM_META_ALT}), "");
                SpellItemEnchantmentEntry const* e = sSpellItemEnchantmentStore.LookupEntry(sk.cur);
                if (e)
                    metaCond = e->EnchantmentCondition;
            }

        // 2b. Enchanted Tear for the meta requirement (counts as red + yellow + blue; unique-equipped: at most one)
        if (metaCond && !p->EnchantmentFitsRequirements(metaCond, -1) && !TearEquipped(p, nullptr))
        {
            uint32 const tear = FirstExisting({GEM_TEAR});
            Sock* best = nullptr;
            for (uint32 want : {kSocketColorBlue, kSocketColorYellow, kSocketColorRed, 0u})
            {
                for (Sock& sk : socks)
                    if (sk.color == want && sk.color != kSocketColorMeta && todo(sk))
                    {
                        best = &sk;
                        break;
                    }
                if (best)
                    break;
            }
            if (best && tear)
                place(*best, tear, " [meta gem requirement]");
        }

        // 2c. the other sockets
        auto hitPercent = [&]()
        {
            return pvp ? p->GetRatingBonusValue(CR_HIT_MELEE) + p->GetTotalAuraModifier(SPELL_AURA_MOD_HIT_CHANCE)
                       : p->GetRatingBonusValue(CR_HIT_SPELL);
        };
        float const hitCap = pvp ? 5.0f : 17.0f;   // IV PvP "hit cap 5%"; PvE poison (spell) hit cap 17%
        for (Sock& sk : socks)
        {
            if (sk.color == kSocketColorMeta || !todo(sk))
                continue;
            if (sk.cur && IsTear(sk.cur))
                continue;   // never replace the tear we just placed / the user's tear
            uint32 gem = 0;
            char const* why = "";
            uint32 const missing = metaCond ? MissingColors(p, metaCond) : 0;
            if (missing & kSocketColorBlue)
                gem = FirstExisting({GEM_BLUE_FIX}), why = " [meta gem requirement]";
            else if (missing & kSocketColorYellow)
                gem = FirstExisting({GEM_YELLOW_HIT, GEM_YELLOW_HIT_RARE}), why = " [meta gem requirement]";
            else if (missing & kSocketColorRed)
                gem = FirstExisting({GEM_RED, GEM_RED_RARE}), why = " [meta gem requirement]";
            else if (sk.color == kSocketColorYellow)
            {
                if (pvp)
                    gem = FirstExisting({GEM_PVP_MYSTIC});   // owner PvP guide 2026-12-02: Mystic King's Amber in yellow
                else if (hitPercent() < hitCap)
                    gem = FirstExisting({GEM_YELLOW_HIT, GEM_YELLOW_HIT_RARE});
                else
                    gem = FirstExisting({GEM_RED, GEM_RED_RARE});
            }
            else if (pvp && sk.color == kSocketColorBlue)
                gem = FirstExisting({GEM_NIGHTMARE, GEM_TEAR});   // owner PvP guide: Nightmare Tear in blue
            else   // red / blue (ignored colour, TP: "socket red gems into blue sockets") / extra prismatic
            {
                if (!pvp && p->GetUInt32Value(PLAYER_EXPERTISE) < 26)
                    gem = FirstExisting({GEM_RED_EXP, GEM_RED_EXP_RARE});   // TP: Precise rubies while under the expertise cap
                else
                    gem = FirstExisting({GEM_RED, GEM_RED_RARE});
            }
            place(sk, gem, why);
        }

        // ---- 3. meta state ----
        std::vector<std::string> meta;
        bool anyMeta = false;
        MetaReport(p, meta, &anyMeta);
        for (auto& m : meta)
            Add(out, m);
        if (!anyMeta)
            Add(out, "No meta gem socketed (head has no meta socket or no empty one).");
        Add(out, Acore::StringFormat("Done: {} enchants, {} extra sockets, {} gems changed ({}, {}).", nEnch, nSock, nGem,
                                      pvp ? "PvP set" : "PvE set", force ? "existing replaced" : "existing kept"));
    }

    // Non-rogue classes: the companions' stat-weight picker.
    void RunGeneric(Player* p, bool pvp, bool force, std::vector<std::string>& out)
    {
        struct Snap
        {
            uint32 perm = 0, sock[MAX_GEM_SOCKETS] = {0, 0, 0}, pris = 0;
        } before[EQUIPMENT_SLOT_END];
        for (uint8 s = EQUIPMENT_SLOT_START; s < EQUIPMENT_SLOT_END; ++s)
            if (Item* it = p->GetItemByPos(INVENTORY_SLOT_BAG_0, s))
            {
                before[s].perm = it->GetEnchantmentId(PERM_ENCHANTMENT_SLOT);
                before[s].pris = it->GetEnchantmentId(PRISMATIC_ENCHANTMENT_SLOT);
                for (uint8 i = 0; i < MAX_GEM_SOCKETS; ++i)
                    before[s].sock[i] = it->GetEnchantmentId(EnchantmentSlot(SOCK_ENCHANTMENT_SLOT + i));
            }
        PlayerbotFactory factory(p, p->GetLevel());
        factory.ApplyEnchantAndGemsNew(true, pvp, !force, -1);
        uint32 n = 0;
        for (uint8 s = EQUIPMENT_SLOT_START; s < EQUIPMENT_SLOT_END; ++s)
        {
            Item* it = p->GetItemByPos(INVENTORY_SLOT_BAG_0, s);
            if (!it)
                continue;
            uint32 const perm = it->GetEnchantmentId(PERM_ENCHANTMENT_SLOT);
            if (perm != before[s].perm)
            {
                ++n;
                Add(out, Acore::StringFormat("{}: {}", kSlotNames[s], EnchText(perm)));
            }
            if (it->GetEnchantmentId(PRISMATIC_ENCHANTMENT_SLOT) != before[s].pris)
            {
                ++n;
                Add(out, Acore::StringFormat("{}: extra socket added", kSlotNames[s]));
            }
            for (uint8 i = 0; i < MAX_GEM_SOCKETS; ++i)
            {
                uint32 const g = it->GetEnchantmentId(EnchantmentSlot(SOCK_ENCHANTMENT_SLOT + i));
                if (g != before[s].sock[i])
                {
                    ++n;
                    Add(out, Acore::StringFormat("{} socket {}: {}", kSlotNames[s], i + 1, GemName(g)));
                }
            }
        }
        MetaReport(p, out);
        Add(out, Acore::StringFormat("Done (generic stat-weight picker, not a guide table for this class): {} changes ({}).", n,
                                      force ? "existing replaced" : "existing kept"));
    }

    bool HandleCheck(ChatHandler* h, Player* p)
    {
        h->SendSysMessage("MyEnchant table (rogue), resolved on this server. PvE / PvP choice per slot, [guide tags]:");
        auto line = [&](char const* tag, ChoiceList const& l, uint8 slot)
        {
            std::string s = Acore::StringFormat("{} {}:", tag, kSlotNames[slot]);
            for (Choice const& c : l)
            {
                Resolved const r = Resolve(c.spell);
                s += Acore::StringFormat(" [{}{}]{}", r.enchant ? EnchText(r.enchant) : "UNRESOLVED spell " + std::to_string(c.spell),
                                         c.skill ? Acore::StringFormat(" needs skill {}", c.skill) : std::string(), c.source);
            }
            h->SendSysMessage(s);
        };
        for (SlotTable const& st : RogueEnchants())
        {
            line("PvE", st.pve, st.slot);
            line("PvP", st.pvp, st.slot);
        }
        for (SocketAdd const& sa : RogueSocketAdds())
        {
            Resolved const r = Resolve(sa.c.spell);
            h->SendSysMessage(Acore::StringFormat("Socket {}: spell {} -> enchant {}{}", kSlotNames[sa.slot], sa.c.spell, r.enchant,
                                                   r.prismatic ? " (prismatic)" : " (fallback id used)"));
        }
        std::vector<std::string> meta;
        MetaReport(p, meta);
        for (auto& m : meta)
            h->SendSysMessage(m);
        return true;
    }

    // Shared by `.myenchant` (the caller) and `.myenchantas <character> ...` (admin, console-capable: bench tests without a client).
    bool DoMyEnchant(ChatHandler* h, Player* p, uint32 security, Optional<std::string> a, Optional<std::string> b)
    {
        if (!p)
            return false;
        if (!g_enable)
        {
            h->SendSysMessage("MyEnchant is switched off (BotTactics.SelfEnchant.Enable = 0).");
            return true;
        }
        if (security < g_minSec.load())
        {
            h->SendSysMessage("Not allowed.");
            return true;
        }
        bool pvp = false, force = false, check = false;
        for (std::string const* w : {a ? &*a : nullptr, b ? &*b : nullptr})
        {
            if (!w)
                continue;
            std::string s = *w;
            for (char& c : s)
                c = char(tolower(c));
            if (s == "pvp")
                pvp = true;
            else if (s == "pve")
                pvp = false;
            else if (s == "force")
                force = true;
            else if (s == "check")
                check = true;
            else
            {
                h->SendSysMessage("Usage: .myenchant [pve|pvp] [force]   (or .myenchant check)");
                return true;
            }
        }
        if (!p->IsAlive() || p->IsInCombat() || p->GetLevel() < 70)
        {
            h->SendSysMessage("MyEnchant: needs a living character (level 70+) out of combat.");
            return true;
        }
        if (check)
            return HandleCheck(h, p);

        std::vector<std::string> out;
        if (p->getClass() == CLASS_ROGUE)
        {
            uint8 const tab = AiFactory::GetPlayerSpecTab(p);
            h->SendSysMessage(Acore::StringFormat("MyEnchant: Rogue ({}), {} set, {}.", tab == 0 ? "Assassination" : tab == 1 ? "Combat" : "Subtlety",
                                                   pvp ? "PvP" : "PvE", force ? "force: existing enchants/gems are replaced" : "only empty slots are filled"));
            RunRogue(p, pvp, force, out);
        }
        else
        {
            h->SendSysMessage(Acore::StringFormat("MyEnchant: {} set, {}.", pvp ? "PvP" : "PvE", force ? "force" : "only empty slots are filled"));
            RunGeneric(p, pvp, force, out);
        }
        for (auto const& l : out)
        {
            h->SendSysMessage(l);
            if (security == SEC_CONSOLE)
                LOG_INFO("module", "[SelfEnchant] {}: {}", p->GetName(), l);
        }
        LOG_INFO("module", "[SelfEnchant] {} {} {} -> {} lines", p->GetName(), pvp ? "pvp" : "pve", force ? "force" : "keep", out.size());
        return true;
    }

    bool HandleMyEnchant(ChatHandler* h, Optional<std::string> a, Optional<std::string> b)
    {
        if (!h->GetSession())
            return false;
        return DoMyEnchant(h, h->GetSession()->GetPlayer(), h->GetSession()->GetSecurity(), a, b);
    }

    bool HandleMyEnchantAs(ChatHandler* h, std::string name, Optional<std::string> a, Optional<std::string> b)
    {
        Player* p = ObjectAccessor::FindPlayerByName(name);
        if (!p)
        {
            h->SendSysMessage("character not online");
            return true;
        }
        return DoMyEnchant(h, p, SEC_CONSOLE, a, b);
    }

    // ------------------------------------------------------------------------------------------------------------------
    // GM gear-guide commands (owner 2026-12-02: guide-exact enchants / gems / glyphs for his warlock and the companions;
    // `.myenchant` only has guide tables for rogues). Console, any online character (player or bot). Slot = a name of
    // kSlotNames or 0-18. No profession check is bypassed: a profession-only enchant needs the profession.
    // ------------------------------------------------------------------------------------------------------------------
    Player* GmTarget(ChatHandler* h, std::string const& name, std::string const& slotArg, uint8& slot, Item*& item)
    {
        Player* p = ObjectAccessor::FindPlayerByName(name);
        if (!p)
        {
            h->SendSysMessage("character not online");
            return nullptr;
        }
        static char const* const kArg[EQUIPMENT_SLOT_END] = {"head", "neck", "shoulders", "body", "chest", "waist", "legs",
                                                             "feet", "wrists", "hands", "finger1", "finger2", "trinket1",
                                                             "trinket2", "back", "mainhand", "offhand", "ranged", "tabard"};
        slot = EQUIPMENT_SLOT_END;
        for (uint8 i = 0; i < EQUIPMENT_SLOT_END; ++i)
            if (slotArg == kArg[i] || slotArg == std::to_string(i))
                slot = i;
        item = slot < EQUIPMENT_SLOT_END ? p->GetItemByPos(INVENTORY_SLOT_BAG_0, slot) : nullptr;
        if (!item)
        {
            h->SendSysMessage("no item worn in that slot");
            return nullptr;
        }
        return p;
    }

    // .btenchant <name> <slot> <enchant spell id>
    bool HandleBtEnchant(ChatHandler* h, std::string name, std::string slotArg, uint32 spellId)
    {
        uint8 slot;
        Item* item;
        Player* p = GmTarget(h, name, slotArg, slot, item);
        if (!p)
            return true;
        Resolved r = Resolve(spellId);
        SpellItemEnchantmentEntry const* e = r.enchant ? sSpellItemEnchantmentStore.LookupEntry(r.enchant) : nullptr;
        std::string res;
        if (!e || !r.spell)
            res = "not an enchant spell";
        else if (e->requiredSkill && (!p->HasSkill(e->requiredSkill) || p->GetSkillValue(e->requiredSkill) < e->requiredSkillValue))
            res = Acore::StringFormat("needs skill {} {}", e->requiredSkill, e->requiredSkillValue);
        else if (!r.prismatic && !item->IsFitToSpellRequirements(r.spell))
            res = "does not fit that item";
        else
        {
            SetPerm(p, item, r.prismatic ? PRISMATIC_ENCHANTMENT_SLOT : PERM_ENCHANTMENT_SLOT, r.enchant);
            res = "ok " + EnchText(r.enchant);
        }
        h->SendSysMessage(Acore::StringFormat("{} {} ({}): {}", p->GetName(), kSlotNames[slot], item->GetTemplate()->Name1, res));
        LOG_INFO("module", "[GearGuide] {} enchant {} {} -> {}", p->GetName(), kSlotNames[slot], spellId, res);
        return true;
    }

    // .btgem <name> <slot> <socket 1-4> <gem item id>   (socket 4 = the extra prismatic socket, e.g. belt buckle)
    bool HandleBtGem(ChatHandler* h, std::string name, std::string slotArg, uint32 socket, uint32 gemItem)
    {
        uint8 slot;
        Item* item;
        Player* p = GmTarget(h, name, slotArg, slot, item);
        if (!p)
            return true;
        uint32 color = 0;
        uint32 const ench = ItemEnchantId(gemItem, &color);
        std::string res;
        uint8 idx = 0;
        if (!ench)
            res = "not a gem";
        else if (socket < 1 || socket > MAX_GEM_SOCKETS + 1)
            res = "socket must be 1-4";
        else
        {
            idx = uint8(socket - 1);
            if (idx == MAX_GEM_SOCKETS)   // the extra socket: first colourless index
            {
                idx = 0;
                while (idx < MAX_GEM_SOCKETS && item->GetTemplate()->Socket[idx].Color)
                    ++idx;
            }
            bool const real = idx < MAX_GEM_SOCKETS && item->GetTemplate()->Socket[idx].Color;
            bool const extra = idx < MAX_GEM_SOCKETS && !real && item->GetEnchantmentId(PRISMATIC_ENCHANTMENT_SLOT);
            if (!real && !extra)
                res = "no such socket on that item";
            else
            {
                SetGem(p, item, idx, ench);
                res = Acore::StringFormat("ok {} in socket {} ({})", GemName(ench), idx + 1,
                                          real ? ColorName(item->GetTemplate()->Socket[idx].Color) : "prismatic");
            }
        }
        h->SendSysMessage(Acore::StringFormat("{} {} ({}): {}", p->GetName(), kSlotNames[slot], item->GetTemplate()->Name1, res));
        LOG_INFO("module", "[GearGuide] {} gem {} s{} {} -> {}", p->GetName(), kSlotNames[slot], socket, gemItem, res);
        return true;
    }

    // .btglyphs <name> <glyph item id> x1..6 : each glyph goes into the first free matching (major / minor) slot; the
    // current glyphs of the character are replaced (same steps as the playerbots "glyph equip" whisper).
    bool HandleBtGlyphs(ChatHandler* h, std::string name, Acore::ChatCommands::Tail rest)
    {
        std::vector<uint32> ids;
        {
            std::istringstream iss{std::string(rest)};
            for (uint32 id; iss >> id;)
                ids.push_back(id);
        }
        Player* p = ObjectAccessor::FindPlayerByName(name);
        if (!p)
        {
            h->SendSysMessage("character not online");
            return true;
        }
        bool used[MAX_GLYPH_SLOT_INDEX] = {};
        std::string res;
        for (uint32 itemId : ids)
        {
            ItemTemplate const* t = sObjectMgr->GetItemTemplate(itemId);
            GlyphPropertiesEntry const* gp = nullptr;
            if (t)
                for (uint8 k = 0; k < MAX_ITEM_PROTO_SPELLS && !gp; ++k)
                    if (SpellInfo const* si = sSpellMgr->GetSpellInfo(t->Spells[k].SpellId))
                        for (uint8 j = 0; j < MAX_SPELL_EFFECTS && !gp; ++j)
                            if (si->Effects[j].Effect == SPELL_EFFECT_APPLY_GLYPH)
                                gp = sGlyphPropertiesStore.LookupEntry(si->Effects[j].MiscValue);
            if (!gp)
            {
                res += Acore::StringFormat(" {}: not a glyph;", itemId);
                continue;
            }
            bool placed = false;
            for (uint8 i = 0; i < MAX_GLYPH_SLOT_INDEX && !placed; ++i)
            {
                GlyphSlotEntry const* gs = sGlyphSlotStore.LookupEntry(p->GetGlyphSlot(i));
                if (used[i] || !gs || gs->TypeFlags != gp->TypeFlags)
                    continue;
                if (uint32 cur = p->GetGlyph(i))
                    if (GlyphPropertiesEntry const* old = sGlyphPropertiesStore.LookupEntry(cur))
                        p->RemoveAurasDueToSpell(old->SpellId);
                p->CastSpell(p, gp->SpellId, true);
                p->SetGlyph(i, gp->Id, true);
                used[i] = placed = true;
            }
            res += Acore::StringFormat(" {} {};", t->Name1, placed ? "ok" : "no free slot");
        }
        p->SendTalentsInfoData(false);
        h->SendSysMessage(p->GetName() + ":" + res);
        LOG_INFO("module", "[GearGuide] {} glyphs:{}", p->GetName(), res);
        return true;
    }

    // .btgemall <name> <meta> <red> <yellow> <blue> [prismatic]: every socket of the worn gear gets the guide's gem for the
    // socket's colour (extra prismatic socket: [prismatic], default the red one). Replaces what is there.
    bool HandleBtGemAll(ChatHandler* h, std::string name, uint32 meta, uint32 red, uint32 yellow, uint32 blue,
                        Optional<uint32> prismatic)
    {
        Player* p = ObjectAccessor::FindPlayerByName(name);
        if (!p)
        {
            h->SendSysMessage("character not online");
            return true;
        }
        uint32 const eMeta = ItemEnchantId(meta), eRed = ItemEnchantId(red), eYellow = ItemEnchantId(yellow),
                     eBlue = ItemEnchantId(blue), ePris = ItemEnchantId(prismatic ? *prismatic : red);
        if (!eMeta || !eRed || !eYellow || !eBlue || !ePris)
        {
            h->SendSysMessage("one of the gem ids is not a gem");
            return true;
        }
        uint32 placed = 0;
        for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
        {
            Item* item = p->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
            if (!item)
                continue;
            for (uint8 i = 0; i < MAX_GEM_SOCKETS; ++i)
            {
                uint32 const col = item->GetTemplate()->Socket[i].Color;
                uint32 ench = 0;
                if (col & kSocketColorMeta)
                    ench = eMeta;
                else if (col & kSocketColorRed)
                    ench = eRed;
                else if (col & kSocketColorYellow)
                    ench = eYellow;
                else if (col & kSocketColorBlue)
                    ench = eBlue;
                else if (!col && item->GetEnchantmentId(PRISMATIC_ENCHANTMENT_SLOT))
                {
                    // the extra socket is the first colourless index; only one
                    bool first = true;
                    for (uint8 k = 0; k < i; ++k)
                        if (!item->GetTemplate()->Socket[k].Color)
                            first = false;
                    if (first)
                        ench = ePris;
                }
                if (!ench)
                    continue;
                SetGem(p, item, i, ench);
                ++placed;
            }
        }
        std::vector<std::string> metaLines;
        MetaReport(p, metaLines);
        std::string m;
        for (std::string const& l : metaLines)
            m += " " + l;
        h->SendSysMessage(Acore::StringFormat("{}: {} gems placed.{}", p->GetName(), placed, m));
        LOG_INFO("module", "[GearGuide] {} gemall {} {} {} {} -> {} placed;{}", p->GetName(), meta, red, yellow, blue, placed, m);
        return true;
    }

    class SelfEnchantCommands : public CommandScript
    {
    public:
        SelfEnchantCommands() : CommandScript("BotTacticsSelfEnchantCommands") {}
        ChatCommandTable GetCommands() const override
        {
            static ChatCommandTable root = {
                {"myenchant", HandleMyEnchant, SEC_PLAYER, Console::No},
                {"myenchantas", HandleMyEnchantAs, SEC_ADMINISTRATOR, Console::Yes},
                {"btenchant", HandleBtEnchant, SEC_ADMINISTRATOR, Console::Yes},
                {"btgem", HandleBtGem, SEC_ADMINISTRATOR, Console::Yes},
                {"btglyphs", HandleBtGlyphs, SEC_ADMINISTRATOR, Console::Yes},
                {"btgemall", HandleBtGemAll, SEC_ADMINISTRATOR, Console::Yes},
            };
            return root;
        }
    };

    class SelfEnchantWorld : public WorldScript
    {
    public:
        SelfEnchantWorld() : WorldScript("BotTacticsSelfEnchantWorld", {WORLDHOOK_ON_AFTER_CONFIG_LOAD}) {}
        void OnAfterConfigLoad(bool) override
        {
            g_enable = sConfigMgr->GetOption<bool>("BotTactics.SelfEnchant.Enable", false);
            g_minSec = sConfigMgr->GetOption<uint32>("BotTactics.SelfEnchant.MinSecurity", 0);
        }
    };
}

void AddSC_bot_tactics_selfenchant()
{
    new SelfEnchantCommands();
    new SelfEnchantWorld();
}
