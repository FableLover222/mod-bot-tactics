/*
 * mod-bot-tactics - PvP loadout: in PvP, bots fight with their PvP talents and PvP glyphs (header only).
 *
 * Dual talent spec: talent group 0 keeps the bot's PvE premade (unchanged), talent group 1 holds the PvP premade
 * of the same tree (PremadeSpec.h ResolvePvpPremade, bear -> cat pvp) with that premade's glyphs, chosen by its
 * premade index. Core keeps talents and glyphs per group and saves both, so a switch is one Player::ActivateSpec and
 * nothing is lost on a crash. Group 1 is described by the player setting PlayerbotFactory::PVP_SPEC_SETTING
 * (premade, level, config hash, PvE tree) and rebuilt when any of them is stale.
 *
 * When a bot needs PvP (the "desired" mode, re-evaluated every second for the tracked bots):
 *   - in a battleground / arena or in a battleground / arena queue (Trigger.BG / Trigger.Arena);
 *   - a war-band member (Trigger.Warband);
 *   - a designated world-PvP bot (WorldPvpPct share of the max-level random bots, default 0);
 *   - a companion (Trigger.Companion, needs ApplyToAltBots = 1): a non-random bot whose master is a real player (no
 *     PlayerbotAI, or a self-bot), while bot and master are NOT in a dungeon / raid map and the master is in a duel,
 *     or in a battleground / arena, or in the open world flagged for PvP (IsPvP() or FFA PvP: on a PvP realm that is
 *     most contested zones), or the master or the bot is in combat with a player. Inside a dungeon / raid the
 *     companion goes back to its PvE group at once (next tick out of combat). Companions are found by a sweep every
 *     5 s over the bots of the online real players; they use CompanionRestoreDelaySec (zone edges and sanctuaries do
 *     not flap).
 * Config keys: BotTactics.PvpLoadout.{Enable, MinLevel, Trigger.BG, Trigger.Arena, Trigger.Warband, Trigger.Gate,
 *   Trigger.Companion (0), Bench, WorldPvpPct, ApplyToAltBots, RestoreDelaySec (60), CompanionRestoreDelaySec (300),
 *   MaxSwitchesPerTick, Log, PremadeOverride.<class>.<tree>}.
 * PvE comes back RestoreDelaySec after the last need (a requeue in between cancels it), on the next tick out of
 * combat. Battleground / arena entry switches synchronously in OnBattlegroundBeforeAddPlayer (before core resets
 * arena cooldowns and power), so a bot never fights there with its PvE talents. Login heals a bot that was left on
 * the PvP group (crash, shutdown). Bench and arena-ladder bots are pinned: they carry their premade on group 0.
 *
 * Switch side effects (Player::ActivateSpec): the pet is dismissed (summon cooldown cleared outside a running
 * battleground, the AI resummons), totems and summons go, power is zeroed (refilled; in a running battleground the
 * old percentage), Titan's Grip / shaman dual wield are re-applied when the new group has them and an off-hand the
 * old group could not hold is re-equipped on the way back. Strategies are rebuilt for the new talents; modules that
 * set their own strategies (war-bands) re-apply them through AfterSwitchHooks().
 *
 * Gear (step 4, not here): Switch() is the single place a bank PvP kit would be swapped in (before ActivateSpec on
 * the way to PvP, after it on the way back).
 *
 * World thread, except Switch() from OnBattlegroundBeforeAddPlayer (map thread of the entering bot; it touches only
 * that bot). The tracking tables are locked.
 */

#ifndef MOD_BOT_TACTICS_PVP_LOADOUT_H
#define MOD_BOT_TACTICS_PVP_LOADOUT_H

#include "AiFactory.h"
#include "Battleground.h"
#include "Config.h"
#include "GameTime.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "PlayerbotAIConfig.h"
#include "PlayerbotFactory.h"
#include "Playerbots.h"
#include "PremadeSpec.h"
#include "RandomPlayerbotMgr.h"
#include "World.h"
#include "WorldSession.h"

#include <algorithm>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace PvpLoadout
{
    enum class Mode : uint8
    {
        PvE = 0,
        PvP = 1
    };

    inline char const* ModeName(Mode m) { return m == Mode::PvP ? "PvP" : "PvE"; }

    struct Config
    {
        bool enable = true;          // BotTactics.PvpLoadout.Enable
        uint32 minLevel = 10;        // BotTactics.PvpLoadout.MinLevel
        bool triggerBg = true;       // BotTactics.PvpLoadout.Trigger.BG
        bool triggerArena = true;    // BotTactics.PvpLoadout.Trigger.Arena
        bool triggerWarband = true;  // BotTactics.PvpLoadout.Trigger.Warband
        bool triggerGate = false;    // BotTactics.PvpLoadout.Trigger.Gate: gate-duel crowd bots (GateDuels.cpp)
        bool triggerCompanion = false;  // BotTactics.PvpLoadout.Trigger.Companion: alt bots follow their real master
        bool companionFlagged = true;   // BotTactics.PvpLoadout.Trigger.CompanionFlagged: master PvP-flagged in the world
        bool bench = true;           // BotTactics.PvpLoadout.Bench: bench lanes get the PvP premade of their tree
        uint32 worldPct = 0;         // BotTactics.PvpLoadout.WorldPvpPct
        bool altBots = false;        // BotTactics.PvpLoadout.ApplyToAltBots
        uint32 restoreDelayMs = 60000;
        uint32 companionRestoreDelayMs = 300000;  // BotTactics.PvpLoadout.CompanionRestoreDelaySec
        uint32 maxSwitchesPerTick = 3;
        bool log = true;
        int premadeOverride[MAX_CLASSES][3];
        // BotTactics.PvpLoadout.SpecLock = "Mia:resto,Pure:shadow" (owner 2026-12-02): bot name (lower case) -> premade
        // base name. Locked bots keep "<base> pve" on group 0 and "<base> pvp" on the PvP group; whispers and the
        // MultiBot addon cannot change their talents (PlayerbotFactory::specLockedHook), only '.bt pvpspec' can
        std::unordered_map<std::string, std::string> specLock;
    };

    inline Config& Cfg()
    {
        static Config c = []
        {
            Config d;
            for (auto& row : d.premadeOverride)
                row[0] = row[1] = row[2] = -1;
            return d;
        }();
        return c;
    }

    inline void LoadConfig()
    {
        Config& c = Cfg();
        std::string const p = "BotTactics.PvpLoadout.";
        c.enable = sConfigMgr->GetOption<bool>(p + "Enable", true);
        c.minLevel = sConfigMgr->GetOption<uint32>(p + "MinLevel", 10);
        c.triggerBg = sConfigMgr->GetOption<bool>(p + "Trigger.BG", true);
        c.triggerArena = sConfigMgr->GetOption<bool>(p + "Trigger.Arena", true);
        c.triggerWarband = sConfigMgr->GetOption<bool>(p + "Trigger.Warband", true);
        c.triggerGate = sConfigMgr->GetOption<bool>(p + "Trigger.Gate", false);
        c.triggerCompanion = sConfigMgr->GetOption<bool>(p + "Trigger.Companion", false);
        // owner 2026-11-26: PvP-flagged in Icecrown before Trial of the Crusader, Cyan flipped back to PvP right after
        // a "PvE" order - 0 = being flagged alone no longer counts (duel / BG / arena / real PvP combat still do)
        c.companionFlagged = sConfigMgr->GetOption<bool>(p + "Trigger.CompanionFlagged", true);
        c.bench = sConfigMgr->GetOption<bool>(p + "Bench", true);
        c.worldPct = std::min<uint32>(sConfigMgr->GetOption<uint32>(p + "WorldPvpPct", 0), 100);
        c.altBots = sConfigMgr->GetOption<bool>(p + "ApplyToAltBots", false);
        c.restoreDelayMs = sConfigMgr->GetOption<uint32>(p + "RestoreDelaySec", 60) * IN_MILLISECONDS;
        c.companionRestoreDelayMs = sConfigMgr->GetOption<uint32>(p + "CompanionRestoreDelaySec", 300) * IN_MILLISECONDS;
        c.maxSwitchesPerTick = std::max<uint32>(1, sConfigMgr->GetOption<uint32>(p + "MaxSwitchesPerTick", 3));
        c.log = sConfigMgr->GetOption<bool>(p + "Log", true);
        c.specLock.clear();
        {
            std::string const s = sConfigMgr->GetOption<std::string>(p + "SpecLock", "", false);
            size_t pos = 0;
            while (pos < s.size())
            {
                size_t const comma = s.find(',', pos);
                std::string item = s.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
                pos = comma == std::string::npos ? s.size() : comma + 1;
                size_t const colon = item.find(':');
                if (colon == std::string::npos)
                    continue;
                auto trim = [](std::string v)
                {
                    v.erase(0, v.find_first_not_of(" \t"));
                    v.erase(v.find_last_not_of(" \t") + 1);
                    std::transform(v.begin(), v.end(), v.begin(), ::tolower);
                    return v;
                };
                std::string const name = trim(item.substr(0, colon)), base = trim(item.substr(colon + 1));
                if (!name.empty() && !base.empty())
                    c.specLock[name] = base;
            }
            for (auto const& [n, b] : c.specLock)
                LOG_INFO("module", "[PvpLoadout] spec lock: {} -> {} pve / {} pvp", n, b, b);
        }
        for (uint32 cls = 1; cls < MAX_CLASSES; ++cls)
            for (uint32 tree = 0; tree < 3; ++tree)
                c.premadeOverride[cls][tree] = sConfigMgr->GetOption<int32>(
                    p + "PremadeOverride." + std::to_string(cls) + "." + std::to_string(tree), -1, false);
        LOG_INFO("module",
                 "[PvpLoadout] enable={} minLevel={} triggers bg={} arena={} warband={} gate={} companion={} bench={} "
                 "worldPct={} altBots={} restoreDelay={}s companionRestoreDelay={}s maxSwitchesPerTick={}",
                 c.enable, c.minLevel, c.triggerBg, c.triggerArena, c.triggerWarband, c.triggerGate, c.triggerCompanion,
                 c.bench, c.worldPct, c.altBots, c.restoreDelayMs / IN_MILLISECONDS,
                 c.companionRestoreDelayMs / IN_MILLISECONDS, c.maxSwitchesPerTick);
    }

    // ------------------------------------------------------------------------------------------------ state
    struct BotState
    {
        uint64 needUntilMs = 0;     // PvP wanted until (hysteresis after the last need)
        uint64 manualUntilMs = 0;   // .bt pvploadout pvp|pve holds the mode until then
        Mode manualMode = Mode::PvE;
        ObjectGuid lostOffhand;     // off-hand the PvP group could not hold (re-equipped on the way back)
        std::string why;            // reason of the last need
    };

    struct State
    {
        std::mutex lock;
        std::unordered_map<uint64, BotState> tracked;  // raw guid -> state (bots that may need a switch)
        std::unordered_set<uint64> pinned;              // bench / ladder bots: never switched
    };

    inline State& S()
    {
        static State s;
        return s;
    }

    inline uint64 NowMs() { return GameTime::GetGameTimeMS().count(); }

    // War-band membership (set by WarBands.cpp; world thread).
    inline std::function<bool(ObjectGuid)>& WarbandMember()
    {
        static std::function<bool(ObjectGuid)> f;
        return f;
    }

    // Gate-duel crowd membership (set by GateDuels.cpp; thread-safe there). Night 2026-11-18: gate bots dueled with their
    // PvE talents and glyphs (bench, same brain: Frost mage vs Assassination rogue 15-1 with the PvP premade, 4-12 with
    // the PvE one; a PvE Affliction build has no Soul Link at all).
    inline std::function<bool(ObjectGuid)>& GateMember()
    {
        static std::function<bool(ObjectGuid)> f;
        return f;
    }

    // Called after every switch (after ResetStrategies): modules re-apply their own strategies.
    inline std::vector<std::function<void(Player*, Mode)>>& AfterSwitchHooks()
    {
        static std::vector<std::function<void(Player*, Mode)>> v;
        return v;
    }

    // Gear set swap (PvpMirror.cpp): called inside Switch(), before the talent group changes on the way to PvP and
    // after it on the way back to PvE. Only bots with a mirrored PvP set do anything.
    inline std::function<void(Player*, Mode)>& GearSwapHook()
    {
        static std::function<void(Player*, Mode)> f;
        return f;
    }

    inline void Pin(ObjectGuid guid)
    {
        std::lock_guard<std::mutex> g(S().lock);
        S().pinned.insert(guid.GetRawValue());
        S().tracked.erase(guid.GetRawValue());
    }

    inline void Unpin(ObjectGuid guid)
    {
        std::lock_guard<std::mutex> g(S().lock);
        S().pinned.erase(guid.GetRawValue());
    }

    inline bool Pinned(ObjectGuid guid)
    {
        std::lock_guard<std::mutex> g(S().lock);
        return S().pinned.count(guid.GetRawValue()) > 0;
    }

    // Start watching a bot (the tick decides). extraNeedMs > 0 keeps PvP wanted that long (leaving a battleground:
    // a requeue right after it keeps the PvP group).
    inline void Track(Player* bot, char const* why, uint64 extraNeedMs = 0)
    {
        if (!bot)
            return;
        std::lock_guard<std::mutex> g(S().lock);
        uint64 const raw = bot->GetGUID().GetRawValue();
        if (S().pinned.count(raw))
            return;
        BotState& st = S().tracked[raw];
        if (extraNeedMs)
            st.needUntilMs = std::max(st.needUntilMs, NowMs() + extraNeedMs);
        st.why = why;
    }

    // ------------------------------------------------------------------------------------------------ queries
    inline bool IsBotPlayer(Player* bot)
    {
        PlayerbotAI* ai = bot ? GET_PLAYERBOT_AI(bot) : nullptr;
        return ai && !IsSelfBot(bot);  // a self-bot is a real player's own character
    }

    // May this bot get a PvP talent group at all (feature on, bot kind, level, not pinned)?
    inline bool Eligible(Player* bot)
    {
        Config const& c = Cfg();
        if (!c.enable || !IsBotPlayer(bot))
            return false;
        if (!c.altBots && !sRandomPlayerbotMgr.IsRandomBot(bot))
            return false;
        if (bot->GetLevel() < c.minLevel)
            return false;
        return !Pinned(bot->GetGUID());
    }

    // The PvP premade for PvE talent tree `tree` (config override, else by name / points), -1 if none.
    inline int PvpPremadeFor(uint8 cls, uint8 tree)
    {
        if (cls >= MAX_CLASSES || tree > 2)
            return -1;
        int const forced = Cfg().premadeOverride[cls][tree];
        if (forced >= 0 && forced < MAX_SPECNO && !BotTacticsPremade::Name(cls, uint32(forced)).empty())
            return forced;
        return BotTacticsPremade::ResolvePvpPremade(cls, tree);
    }

    // BotTactics.PvpLoadout.SpecLock: the locked "<base> pvp" / "<base> pve" premade of this bot, -1 if not locked.
    inline int LockedPremadeIdx(Player* bot, bool pvp)
    {
        auto const& m = Cfg().specLock;
        if (!bot || m.empty())
            return -1;
        std::string n = bot->GetName();
        std::transform(n.begin(), n.end(), n.begin(), ::tolower);
        auto it = m.find(n);
        if (it == m.end())
            return -1;
        std::string const want = it->second + (pvp ? " pvp" : " pve");
        uint8 const cls = bot->getClass();
        for (int i = 0; i < MAX_SPECNO; ++i)
        {
            std::string const& name = sPlayerbotAIConfig.PremadeSpecName[cls][i];
            if (name.empty())
                break;
            if (name == want)
                return i;
        }
        return -1;
    }

    inline bool SpecLocked(Player* bot) { return LockedPremadeIdx(bot, false) >= 0; }

    // A locked bot's PvE group (0, active) is put back on its "<base> pve" premade when its main tree differs.
    inline void EnforceLockPve(Player* bot, char const* why)
    {
        int const pve = LockedPremadeIdx(bot, false);
        if (pve < 0 || bot->GetActiveSpec() != 0)
            return;
        if (pve < 3 && AiFactory::GetPlayerSpecTab(bot) == uint8(pve))
            return;
        PlayerbotFactory::InitTalentsBySpecNo(bot, pve, true);
        PlayerbotFactory factory(bot, bot->GetLevel());
        factory.InitGlyphs(false, pve);
        if (PlayerbotAI* ai = GET_PLAYERBOT_AI(bot))
            ai->ResetStrategies(false);
        LOG_INFO("module", "[PvpLoadout] {} spec lock ({}): PvE group put back on '{}'", bot->GetName(), why,
                 sPlayerbotAIConfig.PremadeSpecName[bot->getClass()][pve]);
    }

    // Hash of a premade's config lines: a config change rebuilds the PvP groups built from it.
    inline uint32 PremadeHash(uint8 cls, int premade)
    {
        uint32 h = 2166136261u;
        auto mix = [&h](std::string const& s)
        {
            for (unsigned char ch : s)
                h = (h ^ ch) * 16777619u;
            h = (h ^ 0xFFu) * 16777619u;
        };
        mix(sPlayerbotAIConfig.PremadeSpecName[cls][premade]);
        mix(sPlayerbotAIConfig.PremadeSpecGlyph[cls][premade]);
        for (uint32 level = 1; level < MAX_LEVEL; ++level)
            if (!sPlayerbotAIConfig.PremadeSpecLink[cls][premade][level].empty())
            {
                mix(std::to_string(level));
                mix(sPlayerbotAIConfig.PremadeSpecLink[cls][premade][level]);
            }
        return h ? h : 1;
    }

    inline uint32 Setting(Player* bot, uint8 idx)
    {
        return bot->GetPlayerSetting(PlayerbotFactory::PVP_SPEC_SETTING, idx).value;
    }

    // Current mode: PvP while the PvP talent group is active, or while group 0 itself carries a PvP premade (bench,
    // ladder, an old "pvp" random roll): such a bot needs no switch.
    inline Mode Current(Player* bot)
    {
        if (PlayerbotFactory::ActivePvpSpecPremade(bot) >= 0)
            return Mode::PvP;
        if (bot->GetActiveSpec() == 0 && sRandomPlayerbotMgr.IsSpecPvp(bot->GetGUID().GetCounter(), bot->getClass()))
            return Mode::PvP;
        return Mode::PvE;
    }

    inline bool Designated(Player* bot)
    {
        uint32 const pct = Cfg().worldPct;
        if (!pct || bot->GetLevel() < sWorld->getIntConfig(CONFIG_MAX_PLAYER_LEVEL) || !sRandomPlayerbotMgr.IsRandomBot(bot))
            return false;
        uint32 x = bot->GetGUID().GetCounter() * 2654435761u;
        x ^= x >> 16;
        return x % 100 < pct;
    }

    inline bool InRunningArena(Player* bot)
    {
        Battleground* bg = bot->InArena() ? bot->GetBattleground() : nullptr;
        return bg && bg->GetStatus() == STATUS_IN_PROGRESS;
    }

    inline bool InRunningBattleground(Player* bot)
    {
        Battleground* bg = bot->InBattleground() ? bot->GetBattleground() : nullptr;
        return bg && bg->GetStatus() == STATUS_IN_PROGRESS;
    }

    // The real player a companion follows: the bot is an alt bot (not a random bot) and its master has no
    // PlayerbotAI (or is a self-bot). nullptr otherwise.
    inline Player* CompanionMaster(Player* bot)
    {
        PlayerbotAI* ai = bot ? GET_PLAYERBOT_AI(bot) : nullptr;
        Player* m = ai ? ai->GetMaster() : nullptr;
        if (!m || m == bot || sRandomPlayerbotMgr.IsRandomBot(bot))
            return nullptr;
        return (!GET_PLAYERBOT_AI(m) || IsSelfBot(m)) ? m : nullptr;
    }

    inline bool InDungeonMap(Player* p)
    {
        Map* map = p->GetMap();
        return map && map->IsDungeon();  // dungeon / raid (battlegrounds and arenas are not)
    }

    // Companion trigger: why the master's alt bot needs PvP (nullptr: it does not).
    inline char const* CompanionNeed(Player* bot)
    {
        Player* m = CompanionMaster(bot);
        if (!m || !m->IsInWorld() || InDungeonMap(bot) || InDungeonMap(m))
            return nullptr;
        if (m->duel)
            return "companion duel";
        if (m->InBattleground())
            return m->InArena() ? "companion arena" : "companion bg";
        if (bot->GetCombatManager().HasPvPCombat() || m->GetCombatManager().HasPvPCombat())
            return "companion pvp combat";
        if (Cfg().companionFlagged && !m->GetMap()->Instanceable() && (m->IsPvP() || m->IsFFAPvP()))
            return "companion flagged";
        return nullptr;
    }

    // A companion inside a dungeon / raid: no hysteresis, back to the PvE build.
    inline bool CompanionMustBePvE(Player* bot)
    {
        Player* m = CompanionMaster(bot);
        return m && (InDungeonMap(bot) || InDungeonMap(m));
    }

    // Why the bot needs PvP right now (nullptr: it does not).
    inline char const* NeedReason(Player* bot)
    {
        Config const& c = Cfg();
        if (bot->InBattleground())
        {
            bool const arena = bot->InArena();
            if (arena ? c.triggerArena : c.triggerBg)
                return arena ? "arena" : "bg";
        }
        for (uint32 i = 0; i < PLAYER_MAX_BATTLEGROUND_QUEUES; ++i)
        {
            BattlegroundQueueTypeId const q = bot->GetBattlegroundQueueTypeId(i);
            if (q == BATTLEGROUND_QUEUE_NONE)
                continue;
            bool const arena = q == BATTLEGROUND_QUEUE_2v2 || q == BATTLEGROUND_QUEUE_3v3 || q == BATTLEGROUND_QUEUE_5v5;
            if (arena ? c.triggerArena : c.triggerBg)
                return arena ? "arena queue" : "bg queue";
        }
        if (c.triggerWarband && WarbandMember() && WarbandMember()(bot->GetGUID()))
            return "warband";
        if (c.triggerGate && GateMember() && GateMember()(bot->GetGUID()))
            return "gate duel";
        if (Designated(bot))
            return "world pvp";
        if (c.triggerCompanion)
            return CompanionNeed(bot);
        return nullptr;
    }

    // A deferred switch waits for: in the world, no teleport / flight / logout, alive, out of combat, not in a
    // running arena (core refuses gear changes there; power would be zeroed mid-fight).
    inline bool CanSwitchNow(Player* bot)
    {
        WorldSession* s = bot->GetSession();
        return bot->IsInWorld() && !bot->IsBeingTeleported() && !bot->IsInFlight() && bot->IsAlive() &&
               !bot->IsInCombat() && !InRunningArena(bot) && s && !s->PlayerLogout() &&
               !bot->duel;  // (Trigger.Gate: not between the request and the end of a duel - the switch dismisses the pet and resets power)
    }

    // ------------------------------------------------------------------------------------------------ switching
    inline void FixWeaponAbilities(Player* bot)
    {
        if (bot->getClass() == CLASS_SHAMAN && bot->HasSpell(30798 /* Dual Wield talent */))
        {
            bot->SetSkill(SKILL_DUAL_WIELD, 0, 1, 1);
            bot->SetCanDualWield(true);
        }
        if (bot->HasTalent(46917 /* Titan's Grip */, bot->GetActiveSpec()) && !bot->CanTitanGrip())
            bot->SetCanTitanGrip(true);
    }

    inline void ReequipOffhand(Player* bot, ObjectGuid guid)
    {
        if (!guid || bot->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_OFFHAND))
            return;
        Item* item = bot->GetItemByGuid(guid);
        if (!item || item->IsEquipped())
            return;
        uint16 dest;
        if (bot->CanEquipItem(EQUIPMENT_SLOT_OFFHAND, dest, item, false) != EQUIP_ERR_OK)
            return;
        bot->SwapItem(item->GetPos(), dest);
    }

    // Builds talent group 1 for `premade` (resets it first). Group 1 must be active.
    inline void BuildPvpGroup(Player* bot, int premade, uint8 tree)
    {
        PlayerbotFactory::InitTalentsBySpecNo(bot, premade, true, false);
        bot->UpdatePlayerSetting(PlayerbotFactory::PVP_SPEC_SETTING, PlayerbotFactory::PVP_SET_PREMADE, uint32(premade) + 1);
        bot->UpdatePlayerSetting(PlayerbotFactory::PVP_SPEC_SETTING, PlayerbotFactory::PVP_SET_LEVEL, bot->GetLevel());
        bot->UpdatePlayerSetting(PlayerbotFactory::PVP_SPEC_SETTING, PlayerbotFactory::PVP_SET_HASH,
                                 PremadeHash(bot->getClass(), premade));
        bot->UpdatePlayerSetting(PlayerbotFactory::PVP_SPEC_SETTING, PlayerbotFactory::PVP_SET_TREE, uint32(tree) + 1);
        PlayerbotFactory factory(bot, bot->GetLevel());
        factory.InitGlyphs(false, premade);
    }

    inline std::string GlyphText(Player* bot)
    {
        std::string out;
        for (uint8 slot = 0; slot < MAX_GLYPH_SLOT_INDEX; ++slot)
            out += (slot ? "," : "") + std::to_string(bot->GetGlyph(slot));
        return out;
    }

    inline std::string PointsText(Player* bot)
    {
        uint8 pts[3] = {0, 0, 0};
        bot->GetTalentTreePoints(pts);
        return std::to_string(pts[0]) + "/" + std::to_string(pts[1]) + "/" + std::to_string(pts[2]);
    }

    // The only place that changes a bot's talent group. `entering`: from OnBattlegroundBeforeAddPlayer (combat and
    // the running checks do not apply; power is refilled for the fight). Returns true if the mode changed.
    inline bool Switch(Player* bot, Mode to, char const* why, bool entering = false)
    {
        // PvE = talent group 0 active (also heals a group 1 whose setting was lost, e.g. EnablePlayerSettings = 0).
        if (!bot || (to == Mode::PvP ? Current(bot) == Mode::PvP : bot->GetActiveSpec() == 0))
            return false;
        uint8 const cls = bot->getClass();
        int premade = -1;
        uint8 tree = 0;
        bool rebuilt = false;
        if (to == Mode::PvP)
        {
            if (bot->GetActiveSpec() != 0)
                return false;  // a group 1 we did not build (manual "talents switch 2"): leave it
            EnforceLockPve(bot, why);  // SpecLock: group 0 first, the PvP tree follows it
            tree = AiFactory::GetPlayerSpecTab(bot);
            premade = PvpPremadeFor(cls, tree);
            if (int const lp = LockedPremadeIdx(bot, true); lp >= 0)
                premade = lp;
            if (premade < 0)
                return false;
            rebuilt = bot->GetSpecsCount() <= PlayerbotFactory::PVP_TALENT_GROUP ||
                      Setting(bot, PlayerbotFactory::PVP_SET_PREMADE) != uint32(premade) + 1 ||
                      Setting(bot, PlayerbotFactory::PVP_SET_LEVEL) != bot->GetLevel() ||
                      Setting(bot, PlayerbotFactory::PVP_SET_HASH) != PremadeHash(cls, premade) ||
                      Setting(bot, PlayerbotFactory::PVP_SET_TREE) != uint32(tree) + 1;
        }
        else if (bot->GetActiveSpec() == 0)
            return false;

        if (to == Mode::PvP && GearSwapHook())
            GearSwapHook()(bot, Mode::PvP);

        uint64 const t0 = NowMs();
        float const hpPct = bot->GetMaxHealth() ? float(bot->GetHealth()) / float(bot->GetMaxHealth()) : 1.0f;
        Powers const pw = bot->getPowerType();
        float const powerPct = bot->GetMaxPower(pw) ? float(bot->GetPower(pw)) / float(bot->GetMaxPower(pw)) : 1.0f;
        float const manaPct =
            bot->GetMaxPower(POWER_MANA) ? float(bot->GetPower(POWER_MANA)) / float(bot->GetMaxPower(POWER_MANA)) : 1.0f;
        Item* offhand = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_OFFHAND);
        ObjectGuid const offhandGuid = offhand ? offhand->GetGUID() : ObjectGuid::Empty;

        // (step 4: the PvP gear kit goes on here, before the talents, so the off-hand check below finds PvP weapons)
        if (to == Mode::PvP)
        {
            if (bot->GetSpecsCount() <= PlayerbotFactory::PVP_TALENT_GROUP)
                bot->UpdateSpecCount(PlayerbotFactory::PVP_TALENT_GROUP + 1);
            bot->ActivateSpec(PlayerbotFactory::PVP_TALENT_GROUP);
            if (rebuilt)
                BuildPvpGroup(bot, premade, tree);
        }
        else
        {
            premade = PlayerbotFactory::ActivePvpSpecPremade(bot);
            bot->ActivateSpec(0);
            // Levels gained on the PvP group: the PvE group gets its points now (as AutoPickTalents would).
            if (bot->GetFreeTalentPoints() > 0)
            {
                PlayerbotFactory factory(bot, bot->GetLevel());
                factory.InitTalentsTree(true, true, sRandomPlayerbotMgr.IsRandomBot(bot));
                factory.InitGlyphs(true);
                factory.InitPetTalents();
            }
            EnforceLockPve(bot, why);
        }
        FixWeaponAbilities(bot);
        if (to == Mode::PvE && GearSwapHook())
            GearSwapHook()(bot, Mode::PvE);

        // Off-hand: ActivateSpec moves an off-hand the new group cannot hold to the bags; it goes back on with the
        // group that can.
        ObjectGuid lostOffhand;
        {
            std::lock_guard<std::mutex> g(S().lock);
            auto it = S().tracked.find(bot->GetGUID().GetRawValue());
            if (it != S().tracked.end())
            {
                lostOffhand = it->second.lostOffhand;
                it->second.lostOffhand = ObjectGuid::Empty;
            }
        }
        if (lostOffhand)
            ReequipOffhand(bot, lostOffhand);
        if (offhandGuid && !bot->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_OFFHAND))
        {
            std::lock_guard<std::mutex> g(S().lock);
            S().tracked[bot->GetGUID().GetRawValue()].lostOffhand = offhandGuid;
        }

        // Power: ActivateSpec zeroed it. Entering a battleground / arena, or outside one: full (arena entry gets the
        // same from core); in a running battleground the old share.
        if (entering || !InRunningBattleground(bot))
            bot->ResetAllPowers();
        else if (bot->IsAlive())
        {
            bot->SetHealth(std::max<uint32>(1, uint32(float(bot->GetMaxHealth()) * hpPct)));
            if (bot->GetMaxPower(POWER_MANA))
                bot->SetPower(POWER_MANA, uint32(float(bot->GetMaxPower(POWER_MANA)) * manaPct));
            if (pw != POWER_MANA && bot->GetMaxPower(pw))
                bot->SetPower(pw, uint32(float(bot->GetMaxPower(pw)) * powerPct));
        }
        // Pet: dismissed by ActivateSpec; the AI resummons it. Raise Dead has a 3 min cooldown outside arenas.
        if (!InRunningBattleground(bot))
            bot->RemoveSpellCooldown(46584 /* Raise Dead */, true);

        if (PlayerbotAI* ai = GET_PLAYERBOT_AI(bot))
            ai->ResetStrategies(false);
        for (auto const& hook : AfterSwitchHooks())
            hook(bot, to);

        if (Cfg().log)
            LOG_INFO("module", "[PvpLoadout] {} (lvl {}) {}->{} ({}) premade {} '{}'{} talents {} glyphs [{}] {}ms",
                     bot->GetName(), bot->GetLevel(), ModeName(to == Mode::PvP ? Mode::PvE : Mode::PvP), ModeName(to),
                     why, premade, premade >= 0 ? BotTacticsPremade::Name(cls, uint32(premade)) : std::string(),
                     rebuilt ? " (built)" : "", PointsText(bot), GlyphText(bot), NowMs() - t0);
        return true;
    }

    // PvP when the bot needs it now (synchronous, out of combat only). War-band empowerment calls this so the gear
    // roll that follows already scores for the PvP talents.
    inline bool SwitchIfNeeded(Player* bot, char const* why)
    {
        if (!Eligible(bot) || Current(bot) == Mode::PvP || !NeedReason(bot) || !CanSwitchNow(bot))
            return false;
        Track(bot, why);
        return Switch(bot, Mode::PvP, why);
    }

    // Randomize is about to re-roll talents: back to the PvE group first (PlayerbotFactory::beforeRespecHook).
    inline void BeforeRespec(Player* bot, char const* why)
    {
        if (bot && PlayerbotFactory::ActivePvpSpecPremade(bot) >= 0)
            Switch(bot, Mode::PvE, why);
    }

    // ------------------------------------------------------------------------------------------------ hooks
    // OnBattlegroundBeforeAddPlayer: the safety net for every way into a battleground / arena (queue, bench, GM).
    inline void OnEnterBattleground(Battleground* bg, Player* bot)
    {
        Config const& c = Cfg();
        if (!bg || !(bg->isArena() ? c.triggerArena : c.triggerBg) || !Eligible(bot) || Current(bot) == Mode::PvP)
            return;
        Track(bot, bg->isArena() ? "arena" : "bg");
        Switch(bot, Mode::PvP, bg->isArena() ? "arena enter" : "bg enter", true);
    }

    // .bt pvploadout <bot> pvp|pve: hold that mode for 10 minutes (tick does the switch); auto: back to the rules.
    inline void SetManual(Player* bot, int mode)
    {
        std::lock_guard<std::mutex> g(S().lock);
        BotState& st = S().tracked[bot->GetGUID().GetRawValue()];
        if (mode < 0)
            st.manualUntilMs = 0;
        else
        {
            st.manualUntilMs = NowMs() + 10 * MINUTE * IN_MILLISECONDS;
            st.manualMode = mode ? Mode::PvP : Mode::PvE;
        }
        st.why = "manual";
    }

    // ------------------------------------------------------------------------------------------------ tick
    // Every second (world thread): tracked bots get the mode they need, a few switches per tick.
    // Every 5th tick: the alt bots of online real players that need PvP are tracked (the tick then switches them).
    inline void SweepCompanions()
    {
        for (auto const& [guid, p] : ObjectAccessor::GetPlayers())
        {
            if (!p || !p->IsInWorld() || (GET_PLAYERBOT_AI(p) && !IsSelfBot(p)))
                continue;
            PlayerbotMgr* mgr = GET_PLAYERBOT_MGR(p);
            if (!mgr)
                continue;
            for (auto it = mgr->GetPlayerBotsBegin(); it != mgr->GetPlayerBotsEnd(); ++it)
            {
                Player* bot = it->second;
                if (bot && bot != p && bot->IsInWorld() && Current(bot) != Mode::PvP && Eligible(bot) && CompanionNeed(bot))
                    Track(bot, "companion");
            }
        }
    }

    inline void Tick()
    {
        static uint32 sweepN = 0;
        if (Cfg().enable && Cfg().triggerCompanion && Cfg().altBots && ++sweepN % 5 == 0)
            SweepCompanions();
        std::vector<uint64> guids;
        {
            std::lock_guard<std::mutex> g(S().lock);
            guids.reserve(S().tracked.size());
            for (auto const& [raw, st] : S().tracked)
                guids.push_back(raw);
        }
        uint32 budget = Cfg().maxSwitchesPerTick;
        uint64 const now = NowMs();
        for (uint64 raw : guids)
        {
            Player* bot = ObjectAccessor::FindPlayer(ObjectGuid(raw));
            BotState st;
            {
                std::lock_guard<std::mutex> g(S().lock);
                auto it = S().tracked.find(raw);
                if (it == S().tracked.end())
                    continue;
                if (!bot || S().pinned.count(raw))
                {
                    S().tracked.erase(it);  // offline: login heals it
                    continue;
                }
                st = it->second;
            }
            bool const manual = st.manualUntilMs > now;
            Mode want = Mode::PvE;
            std::string why = "restore";
            if (manual)
            {
                want = st.manualMode;
                why = "manual";
            }
            else if (Eligible(bot))
            {
                if (char const* need = NeedReason(bot))
                {
                    want = Mode::PvP;
                    why = need;
                    std::lock_guard<std::mutex> g(S().lock);
                    auto it = S().tracked.find(raw);
                    if (it != S().tracked.end())
                    {
                        it->second.needUntilMs =
                            now + (strncmp(need, "companion", 9) == 0 ? Cfg().companionRestoreDelayMs : Cfg().restoreDelayMs);
                        it->second.why = need;
                    }
                }
                else if (st.needUntilMs > now && !(Cfg().triggerCompanion && CompanionMustBePvE(bot)))
                    continue;  // hysteresis: keep what it has
                else
                    why = st.why.empty() ? "restore" : st.why + " over";
            }
            else
                why = "not eligible";

            bool const satisfied = want == Mode::PvP ? Current(bot) == Mode::PvP : bot->GetActiveSpec() == 0;
            if (satisfied)
            {
                if (want == Mode::PvE && !manual)
                {
                    std::lock_guard<std::mutex> g(S().lock);
                    auto it = S().tracked.find(raw);
                    if (it != S().tracked.end() && !it->second.lostOffhand)
                        S().tracked.erase(it);
                }
                continue;
            }
            if (!budget || !CanSwitchNow(bot))
                continue;
            if (Switch(bot, want, why.c_str()))
                --budget;
        }
    }

    // Every 30 s with WorldPvpPct > 0: designated online bots are tracked (they switch on the next tick).
    inline void SweepDesignated()
    {
        if (!Cfg().enable || !Cfg().worldPct)
            return;
        for (auto const& [guid, bot] : sRandomPlayerbotMgr.GetAllBots())
            if (bot && bot->IsInWorld() && Current(bot) != Mode::PvP && Designated(bot) && Eligible(bot))
                Track(bot, "world pvp");
    }

    // Login: a bot left on its PvP group (crash, shutdown, feature turned off) or a designated one is tracked.
    inline void OnLogin(Player* bot)
    {
        if (!IsBotPlayer(bot))
            return;
        if (PlayerbotFactory::ActivePvpSpecPremade(bot) >= 0 || Designated(bot) ||
            (bot->GetActiveSpec() != 0 && sRandomPlayerbotMgr.IsRandomBot(bot)))
            Track(bot, "login");
    }
}

#endif
