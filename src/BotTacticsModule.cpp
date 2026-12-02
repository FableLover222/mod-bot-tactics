/*
 * mod-bot-tactics - registration of our AI contexts into mod-playerbots and the PvP gate.
 *
 * Registration (first world tick): our strategy/trigger/action contexts are appended to the shared
 * registries of all ten class AI contexts (public statics), the same seam mod-dungeon-clear uses.
 * Gate (every second): "bt pvp" is added to a bot's combat engine only while the bot is in a PvP
 * fight (duel, battleground/arena, or its victim is a player) and the feature is enabled for it;
 * removed otherwise. ResetStrategies() drops it; the next sweep re-adds it.
 */

#include "BotTactics.h"
#include "PvpLoadout.h"
#include "Pvp/BtPvp.h"
#include "Pvp/BtTeam.h"
#include "brain/Brain.h"

#include "Chat.h"
#include "CommandScript.h"
#include "Config.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "Group.h"
#include "ArenaTeam.h"
#include "ArenaTeamMgr.h"
#include "CharacterCache.h"
#include "InstanceSaveMgr.h"
#include "ScriptMgr.h"

#include "Ai/Class/Dk/DKAiObjectContext.h"
#include "Ai/Class/Druid/DruidAiObjectContext.h"
#include "Ai/Class/Hunter/HunterAiObjectContext.h"
#include "Ai/Class/Mage/MageAiObjectContext.h"
#include "Ai/Class/Paladin/PaladinAiObjectContext.h"
#include "Ai/Class/Priest/PriestAiObjectContext.h"
#include "Ai/Class/Rogue/RogueAiObjectContext.h"
#include "Ai/Class/Shaman/ShamanAiObjectContext.h"
#include "Ai/Class/Warlock/WarlockAiObjectContext.h"
#include "Ai/Class/Warrior/WarriorAiObjectContext.h"
#include "PlayerbotAI.h"
#include "Playerbots.h"
#include "Value/ArenaCoordValues.h"

#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace Acore::ChatCommands;

namespace
{
    bool g_pvpEnabled = false;
    std::unordered_map<uint64, int> g_overrides;
    std::mutex g_overridesLock;  // ArenaTargetModeHook / GetPvpOverride are called from map threads
    uint32 g_bots_with_pvp = 0;

    int OverrideOf(uint64 raw)
    {
        std::lock_guard<std::mutex> lock(g_overridesLock);
        auto it = g_overrides.find(raw);
        return it == g_overrides.end() ? -1 : it->second;
    }
    int g_arenaTargetMode = 1;  // BotTactics.Arena.TargetMode for bots with the feature on

    constexpr uint32 GATE_SWEEP_MS = 1000;
    char const* const PVP_STRATEGY = "bt pvp";

    template <class Ctx>
    void RegisterClass()
    {
        Ctx::sharedStrategyContexts.Add(new BtStrategyContext());
        Ctx::sharedActionContexts.Add(new BtActionContext());
        Ctx::sharedTriggerContexts.Add(new BtTriggerContext());
    }

    // Config key suffix, class id and default lists (= the former hardcoded tables). Warrior/rogue/DK peel
    // is intentionally empty (bench v2: their peel did not pay); DK and shaman have no default stun.
    struct ClassListDefaults
    {
        char const* key;
        uint8 cls;
        char const* stun;
        char const* escape;
        float stunIntoBreakBelowPct;
        char const* healerCc;  // arena: CC on the enemy healer during the team burst (BotTactics.Pvp.HealerCc.*)
        char const* chainStun;  // arena CC chain: stuns for the kill target (BotTactics.Pvp.Chain.Stun.*)
        char const* chainCc;    // arena CC chain: CC for the enemy healer / off target (BotTactics.Pvp.Chain.Cc.*)
        char const* peel;       // war-band: peel the band healer's attacker (BotTactics.Warband.Team.Peel.*)
    };

    constexpr ClassListDefaults CLASS_LIST_DEFAULTS[] = {
        {"Warrior", CLASS_WARRIOR, "concussion blow, shockwave", "", 0.0f, "intimidating shout",
         "concussion blow, shockwave", "intimidating shout", "concussion blow, intimidating shout, hamstring"},
        {"Paladin", CLASS_PALADIN, "hammer of justice", "hammer of justice, repentance", 0.0f,
         "repentance, hammer of justice", "hammer of justice", "repentance", "hammer of justice, repentance"},
        {"Hunter", CLASS_HUNTER, "intimidation", "scatter shot", 0.0f, "scatter shot, freezing arrow", "intimidation",
         "scatter shot, freezing arrow", "scatter shot, intimidation, concussive shot, wing clip"},
        {"Rogue", CLASS_ROGUE, "cheap shot", "", 0.0f, "blind, gouge", "cheap shot, kidney shot", "blind, gouge",
         "kidney shot, gouge, blind"},
        {"Priest", CLASS_PRIEST, "psychic horror", "psychic scream", 0.0f, "silence, psychic scream", "psychic horror",
         "psychic scream, psychic horror", "psychic horror, psychic scream"},
        {"DeathKnight", CLASS_DEATH_KNIGHT, "", "", 0.0f, "strangulate", "", "strangulate, hungering cold",
         "chains of ice, hungering cold"},
        {"Shaman", CLASS_SHAMAN, "", "hex, frost shock", 0.0f, "hex", "", "hex", "frost shock, hex"},
        {"Mage", CLASS_MAGE, "deep freeze", "frost nova, polymorph", 20.0f, "polymorph", "deep freeze",
         "polymorph, dragon's breath", "deep freeze, frost nova, polymorph, cone of cold"},
        {"Warlock", CLASS_WARLOCK, "shadowfury", "howl of terror, death coil, fear", 0.0f, "fear, death coil",
         "shadowfury", "fear, howl of terror, death coil", "death coil, shadowfury, fear"},
        {"Druid", CLASS_DRUID, "bash, maim", "cyclone, entangling roots", 0.0f, "cyclone", "bash, maim", "cyclone",
         "bash, maim, cyclone, entangling roots"},
    };

    // War-band burst sync (BotTactics.Warband.Team.Burst.<Class>): offensive cooldowns, tried in order; unknown spells
    // are skipped. BotTactics.Warband.Team.Burst.All (racials) is appended to every class.
    struct BurstDefault
    {
        uint8 cls;
        char const* burst;
    };
    constexpr BurstDefault BURST_DEFAULTS[] = {
        {CLASS_WARRIOR, "recklessness, death wish"},
        {CLASS_PALADIN, "avenging wrath, divine favor"},
        {CLASS_HUNTER, "bestial wrath, rapid fire"},
        {CLASS_ROGUE, "adrenaline rush, cold blood, shadow dance, killing spree"},
        {CLASS_PRIEST, "power infusion, shadowfiend"},
        {CLASS_DEATH_KNIGHT, "summon gargoyle, hysteria"},
        {CLASS_SHAMAN, "elemental mastery, feral spirit"},
        {CLASS_MAGE, "icy veins, arcane power, presence of mind, combustion, mirror image"},
        {CLASS_WARLOCK, "metamorphosis"},
        {CLASS_DRUID, "berserk, tiger's fury, force of nature, starfall"},
    };

    // "a, B ,c" -> {"a", "b", "c"}: comma separated, trimmed, lowercased, empty entries dropped.
    std::vector<std::string> ParseSpellNames(std::string const& csv)
    {
        std::vector<std::string> out;
        std::string cur;
        auto flush = [&]()
        {
            std::size_t b = cur.find_first_not_of(" \t");
            if (b != std::string::npos)
            {
                std::size_t e = cur.find_last_not_of(" \t");
                out.push_back(cur.substr(b, e - b + 1));
            }
            cur.clear();
        };
        for (char c : csv)
        {
            if (c == ',')
                flush();
            else
                cur.push_back((c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c);
        }
        flush();
        return out;
    }

    std::string JoinNames(std::vector<std::string> const& names)
    {
        std::string out;
        for (std::string const& n : names)
        {
            if (!out.empty())
                out += ", ";
            out += n;
        }
        return out.empty() ? "-" : out;
    }

    void LoadSpellLists(bool debug)
    {
        auto lists = std::make_shared<BtPvp::SpellLists>();
        for (ClassListDefaults const& d : CLASS_LIST_DEFAULTS)
        {
            lists->stun[d.cls] = ParseSpellNames(
                sConfigMgr->GetOption<std::string>(std::string("BotTactics.Pvp.Stun.") + d.key, d.stun));
            lists->escape[d.cls] = ParseSpellNames(
                sConfigMgr->GetOption<std::string>(std::string("BotTactics.Pvp.Escape.") + d.key, d.escape));
            lists->stunIntoBreakBelowPct[d.cls] = sConfigMgr->GetOption<float>(
                std::string("BotTactics.Pvp.StunIntoBreakBelowPct.") + d.key, d.stunIntoBreakBelowPct);
            lists->healerCc[d.cls] = ParseSpellNames(
                sConfigMgr->GetOption<std::string>(std::string("BotTactics.Pvp.HealerCc.") + d.key, d.healerCc));
            lists->chainStun[d.cls] = ParseSpellNames(
                sConfigMgr->GetOption<std::string>(std::string("BotTactics.Pvp.Chain.Stun.") + d.key, d.chainStun));
            lists->chainCc[d.cls] = ParseSpellNames(
                sConfigMgr->GetOption<std::string>(std::string("BotTactics.Pvp.Chain.Cc.") + d.key, d.chainCc));
            lists->peel[d.cls] = ParseSpellNames(
                sConfigMgr->GetOption<std::string>(std::string("BotTactics.Warband.Team.Peel.") + d.key, d.peel));
            for (BurstDefault const& bd : BURST_DEFAULTS)
                if (bd.cls == d.cls)
                    lists->burst[d.cls] = ParseSpellNames(sConfigMgr->GetOption<std::string>(
                        std::string("BotTactics.Warband.Team.Burst.") + d.key, bd.burst));
            for (std::string& n : ParseSpellNames(
                     sConfigMgr->GetOption<std::string>("BotTactics.Warband.Team.Burst.All", "blood fury, berserking")))
                lists->burst[d.cls].push_back(std::move(n));
            if (debug)
                LOG_INFO("module", "mod-bot-tactics: {} stun=[{}] escape=[{}] healerCc=[{}] chainStun=[{}] chainCc=[{}] peel=[{}] burst=[{}]", d.key,
                         JoinNames(lists->stun[d.cls]), JoinNames(lists->escape[d.cls]),
                         JoinNames(lists->healerCc[d.cls]), JoinNames(lists->chainStun[d.cls]),
                         JoinNames(lists->chainCc[d.cls]), JoinNames(lists->peel[d.cls]),
                         JoinNames(lists->burst[d.cls]));
        }
        BtPvp::SetSpellLists(std::move(lists));  // fully built before publishing; never modified afterwards
    }

    void LoadSettings()
    {
        g_pvpEnabled = sConfigMgr->GetOption<bool>("BotTactics.Pvp.Enable", false);
        BtPvp::Settings& s = BtPvp::Get();
        s.killWindowPct = sConfigMgr->GetOption<float>("BotTactics.Pvp.KillWindowPct", 45.0f);
        s.peelPct = sConfigMgr->GetOption<float>("BotTactics.Pvp.PeelPct", 35.0f);
        s.trinketPct = sConfigMgr->GetOption<float>("BotTactics.Pvp.TrinketPct", 60.0f);
        s.killWindowEnable = sConfigMgr->GetOption<bool>("BotTactics.Pvp.KillWindow.Enable", true);
        s.peelEnable = sConfigMgr->GetOption<bool>("BotTactics.Pvp.Peel.Enable", true);
        s.ccBreakEnable = sConfigMgr->GetOption<bool>("BotTactics.Pvp.CcBreak.Enable", true);
        s.stunIntoBreak = sConfigMgr->GetOption<bool>("BotTactics.Pvp.StunIntoBreak", false);
        s.healerCcEnable = sConfigMgr->GetOption<bool>("BotTactics.Pvp.HealerCc.Enable", true);
        s.healerCcPct = sConfigMgr->GetOption<float>("BotTactics.Pvp.HealerCcPct", 60.0f);
        s.chainEnable = sConfigMgr->GetOption<bool>("BotTactics.Pvp.Chain.Enable", true);
        s.chainLeadMs = sConfigMgr->GetOption<uint32>("BotTactics.Pvp.Chain.LeadMs", 300);
        s.debug = sConfigMgr->GetOption<bool>("BotTactics.Debug", false);
        g_arenaTargetMode = int(sConfigMgr->GetOption<uint32>("BotTactics.Arena.TargetMode", 1));
        LoadSpellLists(s.debug);
        LOG_INFO("module",
                 "mod-bot-tactics: pvp={} killWindow={}%({}) peel={}%({}) trinket={}%(ccBreak {}) stunIntoBreak={} "
                 "healerCc={}%({}) chain={}(lead {} ms)",
                 g_pvpEnabled, s.killWindowPct, s.killWindowEnable ? "on" : "off", s.peelPct,
                 s.peelEnable ? "on" : "off", s.trinketPct, s.ccBreakEnable ? "on" : "off", s.stunIntoBreak,
                 s.healerCcPct, s.healerCcEnable ? "on" : "off", s.chainEnable ? "on" : "off", s.chainLeadMs);
    }

    bool InPvpFight(Player* p)
    {
        if (p->duel || p->InBattleground())
            return true;
        Unit* v = p->GetVictim();
        // Engaged war-band member: already while closing in on the prey (opener stun from the chain).
        return v && v->IsPlayer() && (p->IsInCombat() || BtTeam::Get(p));
    }

    bool WantsPvp(Player* p)
    {
        int o = OverrideOf(p->GetGUID().GetRawValue());
        bool enabled = o >= 0 ? o == 1 : g_pvpEnabled;
        return enabled && InPvpFight(p);
    }

    // Arena focus-target mode hook for mod-playerbots ArenaKillTargetValue: bots with the feature
    // on (global or bench override) use BotTactics.Arena.TargetMode; others follow playerbots config.
    std::unordered_map<uint64, int> g_targetModeOverrides;  // guarded by g_overridesLock

    int ArenaTargetModeHook(Player* p)
    {
        {
            std::lock_guard<std::mutex> lock(g_overridesLock);
            auto it = g_targetModeOverrides.find(p->GetGUID().GetRawValue());
            if (it != g_targetModeOverrides.end())
                return it->second;
        }
        int o = OverrideOf(p->GetGUID().GetRawValue());
        bool enabled = o >= 0 ? o == 1 : g_pvpEnabled;
        return enabled ? g_arenaTargetMode : -1;
    }

    void Sweep()
    {
        uint32 count = 0;
        for (auto const& [guid, p] : ObjectAccessor::GetPlayers())
        {
            if (!p || !p->IsInWorld())
                continue;
            PlayerbotAI* ai = GET_PLAYERBOT_AI(p);
            if (!ai || IsSelfBot(p))
                continue;
            bool want = WantsPvp(p);
            bool has = ai->HasStrategy(PVP_STRATEGY, BOT_STATE_COMBAT);
            if (want && !has)
            {
                ai->ChangeStrategy(std::string("+") + PVP_STRATEGY, BOT_STATE_COMBAT);
                if (BtPvp::Get().debug)
                    LOG_INFO("module", "[BT] +bt pvp for {} (now has: {})", p->GetName(),
                             ai->HasStrategy(PVP_STRATEGY, BOT_STATE_COMBAT));
            }
            else if (!want && has)
                ai->ChangeStrategy(std::string("-") + PVP_STRATEGY, BOT_STATE_COMBAT);
            if (want)
                ++count;
        }
        g_bots_with_pvp = count;
    }
}

namespace BotTactics
{
    bool PvpEnabled() { return g_pvpEnabled; }
    void SetPvpEnabled(bool on) { g_pvpEnabled = on; }

    void SetPvpOverride(ObjectGuid guid, int state)
    {
        std::lock_guard<std::mutex> lock(g_overridesLock);
        if (state < 0)
            g_overrides.erase(guid.GetRawValue());
        else
            g_overrides[guid.GetRawValue()] = state;
    }

    void ClearPvpOverrides()
    {
        std::lock_guard<std::mutex> lock(g_overridesLock);
        g_overrides.clear();
    }

    int GetPvpOverride(ObjectGuid guid) { return OverrideOf(guid.GetRawValue()); }

    void SetTargetModeOverride(ObjectGuid guid, int mode)
    {
        std::lock_guard<std::mutex> lock(g_overridesLock);
        if (mode < 0)
            g_targetModeOverrides.erase(guid.GetRawValue());
        else
            g_targetModeOverrides[guid.GetRawValue()] = mode;
    }
}

class BotTacticsWorld : public WorldScript
{
public:
    BotTacticsWorld() : WorldScript("BotTacticsWorld", {WORLDHOOK_ON_UPDATE, WORLDHOOK_ON_AFTER_CONFIG_LOAD}) {}

    void OnAfterConfigLoad(bool /*reload*/) override
    {
        LoadSettings();
        PvpLoadout::LoadConfig();
        Brain::LoadConfig();
    }

    void OnUpdate(uint32 diff) override
    {
        if (!_registered)
        {
            _registered = true;
            LoadSettings();  // OnAfterConfigLoad at startup can fire before this script exists
            PvpLoadout::LoadConfig();
            PlayerbotFactory::beforeRespecHook = &PvpLoadout::BeforeRespec;
            PlayerbotFactory::specLockedHook = &PvpLoadout::SpecLocked;
            ArenaKillTargetValue::targetModeHook = &ArenaTargetModeHook;
            Brain::LoadConfig();
            Brain::Install();
            RegisterClass<WarriorAiObjectContext>();
            RegisterClass<PaladinAiObjectContext>();
            RegisterClass<DruidAiObjectContext>();
            RegisterClass<DKAiObjectContext>();
            RegisterClass<HunterAiObjectContext>();
            RegisterClass<MageAiObjectContext>();
            RegisterClass<PriestAiObjectContext>();
            RegisterClass<RogueAiObjectContext>();
            RegisterClass<ShamanAiObjectContext>();
            RegisterClass<WarlockAiObjectContext>();
            LOG_INFO("module", "mod-bot-tactics: registered 'bt pvp' into all class registries of mod-playerbots.");
        }
        _sweepMs += diff;
        if (_sweepMs < GATE_SWEEP_MS)
            return;
        _sweepMs = 0;
        Sweep();
        PvpLoadout::Tick();
        if (++_designatedSweeps >= 30)
        {
            _designatedSweeps = 0;
            PvpLoadout::SweepDesignated();
        }
    }

private:
    bool _registered = false;
    uint32 _sweepMs = 0;
    uint32 _designatedSweeps = 0;
};

Acore::ChatCommands::ChatCommandTable BotTacticsRareDrakeTable();   // RareDrake.cpp
Acore::ChatCommands::ChatCommandTable BotTacticsInviteGearTable();   // InviteGear.cpp
Acore::ChatCommands::ChatCommandTable BotTacticsCompanionGearTable();   // CompanionGear.cpp
Acore::ChatCommands::ChatCommandTable BotTacticsGuild80Table();   // GuildLevel80.cpp
Acore::ChatCommands::ChatCommandTable BotTacticsPvpMirrorTable();   // PvpMirror.cpp
Acore::ChatCommands::ChatCommandTable BotTacticsBgRegearTable();   // BgRegear.cpp

class BotTacticsCommand : public CommandScript
{
public:
    BotTacticsCommand() : CommandScript("BotTacticsCommand") {}

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable rareDrakeTable = BotTacticsRareDrakeTable();  // the builder keeps a reference: not a temporary
        static ChatCommandTable inviteGearTable = BotTacticsInviteGearTable();
        static ChatCommandTable companionGearTable = BotTacticsCompanionGearTable();
        static ChatCommandTable guild80Table = BotTacticsGuild80Table();
        static ChatCommandTable pvpMirrorTable = BotTacticsPvpMirrorTable();
        static ChatCommandTable bgRegearTable = BotTacticsBgRegearTable();
        static ChatCommandTable btTable = {
            {"pvp", HandlePvp, SEC_GAMEMASTER, Console::Yes},
            {"status", HandleStatus, SEC_GAMEMASTER, Console::Yes},
            {"pvploadout", HandlePvpLoadout, SEC_GAMEMASTER, Console::Yes},
            {"pvpspec", HandlePvpSpec, SEC_ADMINISTRATOR, Console::Yes},
            {"arenakick", HandleArenaKick, SEC_ADMINISTRATOR, Console::Yes},
            {"raredrake", rareDrakeTable},
            {"invitegear", inviteGearTable},
            {"cgear", companionGearTable},
            {"guild80", guild80Table},
            {"pvpmirror", pvpMirrorTable},
            {"bgregear", bgRegearTable},
            {"unbind", HandleUnbindGroup, SEC_GAMEMASTER, Console::No},
        };
        static ChatCommandTable root = {
            {"bt", btTable},
        };
        return root;
    }

    // .bt unbind [mapId] - owner request 2026-11-19: clear the instance/raid lockouts of the caller AND every member of
    // his group (bots included) in one go, like ".instance unbind all" per character. The bind of the map a member is
    // standing on is kept (same rule as the core command). Without mapId: all maps, all difficulties.
    static bool HandleUnbindGroup(ChatHandler* handler, Optional<uint16> mapArg)
    {
        Player* me = handler->GetSession() ? handler->GetSession()->GetPlayer() : nullptr;
        if (!me)
            return false;
        uint16 const mapId = mapArg ? *mapArg : 0;
        std::vector<Player*> members{me};
        if (Group* group = me->GetGroup())
            for (GroupReference* ref = group->GetFirstMember(); ref; ref = ref->next())
                if (Player* m = ref->GetSource())
                    if (m != me && m->IsInWorld())
                        members.push_back(m);
        uint32 total = 0, chars = 0;
        for (Player* m : members)
        {
            uint32 const currentMapId = m->GetMapId();
            uint32 n = 0;
            for (uint8 i = 0; i < MAX_DIFFICULTY; ++i)
            {
                BoundInstancesMap const& binds = sInstanceSaveMgr->PlayerGetBoundInstances(m->GetGUID(), Difficulty(i));
                for (BoundInstancesMap::const_iterator itr = binds.begin(); itr != binds.end();)
                {
                    if (itr->first != currentMapId && (!mapId || mapId == itr->first))
                    {
                        sInstanceSaveMgr->PlayerUnbindInstance(m->GetGUID(), itr->first, Difficulty(i), true, m);
                        itr = binds.begin();
                        ++n;
                    }
                    else
                        ++itr;
                }
            }
            total += n;
            if (n)
                ++chars;
        }
        handler->PSendSysMessage("[bt] unbind: {} lockout(s) cleared on {} of {} character(s){}", total, chars,
            uint32(members.size()), mapId ? (" for map " + std::to_string(mapId)) : std::string(" (all maps)"));
        return true;
    }

    static bool HandlePvp(ChatHandler* handler, std::string onOff)
    {
        if (onOff == "on" || onOff == "1")
            g_pvpEnabled = true;
        else if (onOff == "off" || onOff == "0")
            g_pvpEnabled = false;
        else
        {
            handler->SendSysMessage("Usage: .bt pvp on|off");
            return false;
        }
        handler->PSendSysMessage("bt pvp is now {} (applies within a second).", g_pvpEnabled ? "ON" : "OFF");
        LOG_INFO("module", "mod-bot-tactics: pvp switched {}", g_pvpEnabled ? "on" : "off");
        return true;
    }

    static bool HandleStatus(ChatHandler* handler)
    {
        BtPvp::Settings const& s = BtPvp::Get();
        handler->PSendSysMessage("bt pvp: {} | bots in a PvP fight with it now: {} | overrides: {} | killWindow {}% "
                                 "peel {}% trinket {}%",
                                 g_pvpEnabled ? "ON" : "OFF", g_bots_with_pvp, uint32(g_overrides.size()),
                                 s.killWindowPct, s.peelPct, s.trinketPct);
        LOG_INFO("module", "[BT] status: pvp={} withPvpNow={} overrides={}", g_pvpEnabled, g_bots_with_pvp,
                 uint32(g_overrides.size()));
        return true;
    }

    // .bt pvploadout <bot> [status|pvp|pve|auto]: the bot's talent groups; pvp / pve hold that mode for 10 minutes
    // (switched by the next tick, out of combat), auto returns to the normal rules.
    // .bt pvpspec <bot> <premade name> (owner 2026-12-02, Mia stuck on Elemental): the PvE talent group (0) gets that
    // premade like the whisper "talents spec <name>" ("<tree> pvp" picks the tree's "pve" premade; the PvP twin is
    // rebuilt from it on the next PvP entry), glyphs re-rolled, spec memory stored
    // .bt arenakick <name> <2|3|5> (owner 2026-12-02 "remove Pure from the previous 3x3 team"): removes the character
    // (online or offline) from its arena team of that bracket; a captain is refused
    static bool HandleArenaKick(ChatHandler* handler, std::string name, uint32 type)
    {
        ObjectGuid const g = sCharacterCache->GetCharacterGuidByName(name);
        if (g.IsEmpty() || (type != 2 && type != 3 && type != 5))
        {
            handler->SendSysMessage("Usage: .bt arenakick <character> <2|3|5>");
            return false;
        }
        ArenaTeam* team = nullptr;
        for (auto const& [id, t] : sArenaTeamMgr->GetArenaTeams())
            if (t && t->GetType() == type && t->IsMember(g))
                team = t;
        uint32 const teamId = team ? team->GetId() : 0;
        if (!team)
        {
            handler->PSendSysMessage("{} is in no {}v{} team.", name, type, type);
            return false;
        }
        if (team->GetCaptain() == g)
        {
            handler->PSendSysMessage("{} is the captain of <{}>: not removed.", name, team->GetName());
            return false;
        }
        team->DelMember(g, true);
        LOG_INFO("module", "[BotTactics] arenakick: {} removed from {}v{} team <{}> ({})", name, type, type,
                 team->GetName(), teamId);
        handler->PSendSysMessage("{} removed from <{}>.", name, team->GetName());
        return true;
    }

    static bool HandlePvpSpec(ChatHandler* handler, std::string name, Tail specName)
    {
        Player* bot = ObjectAccessor::FindPlayerByName(name, false);
        if (!bot)
        {
            handler->SendSysMessage("Usage: .bt pvpspec <bot name> <premade name> (bot must be online)");
            return false;
        }
        uint8 const cls = bot->getClass();
        std::string want(specName);
        if (want.size() > 3 && want.compare(want.size() - 3, 3, "pvp") == 0)
            want = want.substr(0, want.size() - 3) + "pve";
        int specNo = -1;
        for (int i = 0; i < MAX_SPECNO && !sPlayerbotAIConfig.PremadeSpecName[cls][i].empty(); ++i)
            if (sPlayerbotAIConfig.PremadeSpecName[cls][i] == want)
                specNo = i;
        if (specNo < 0)
        {
            handler->PSendSysMessage("{}: premade '{}' not found", bot->GetName(), want);
            return false;
        }
        if (bot->GetActiveSpec() != 0 && PlayerbotFactory::beforeRespecHook)
            PlayerbotFactory::beforeRespecHook(bot, "gm pvpspec");
        PlayerbotFactory::InitTalentsBySpecNo(bot, specNo, true);
        PlayerbotFactory factory(bot, bot->GetLevel());
        factory.InitGlyphs(false, specNo);
        if (PlayerbotAI* ai = GET_PLAYERBOT_AI(bot))
            ai->ResetStrategies(false);
        LOG_INFO("module", "[PvpLoadout] {} gm pvpspec '{}' (premade {}): group {} talents {}", bot->GetName(), want, specNo,
                 bot->GetActiveSpec(), PvpLoadout::PointsText(bot));
        handler->PSendSysMessage("{}: '{}' on talent group {} -> {}", bot->GetName(), want, bot->GetActiveSpec(),
                                 PvpLoadout::PointsText(bot));
        return true;
    }

    static bool HandlePvpLoadout(ChatHandler* handler, std::string name, Optional<std::string> what)
    {
        Player* bot = ObjectAccessor::FindPlayerByName(name, false);
        if (!bot)
        {
            handler->SendSysMessage("Usage: .bt pvploadout <bot name> [status|pvp|pve|auto] (bot must be online)");
            return false;
        }
        std::string const w = what ? *what : "status";
        if (w == "pvp" || w == "pve" || w == "auto")
        {
            PvpLoadout::SetManual(bot, w == "auto" ? -1 : (w == "pvp" ? 1 : 0));
            handler->PSendSysMessage("{}: {} requested (applied by the next tick, out of combat).", bot->GetName(), w);
            return true;
        }
        uint8 const cls = bot->getClass();
        uint32 const stored = sRandomPlayerbotMgr.GetValue(bot->GetGUID().GetCounter(), "specNo");
        // Settings only for bots with a second group (GetPlayerSetting creates missing entries).
        bool const dual = bot->GetSpecsCount() > 1;
        auto setting = [bot, dual](uint8 idx)
        { return dual ? bot->GetPlayerSetting(PlayerbotFactory::PVP_SPEC_SETTING, idx).value : 0; };
        uint32 const pvp = setting(PlayerbotFactory::PVP_SET_PREMADE);
        std::string const pveName = stored ? BotTacticsPremade::Name(cls, stored - 1) : std::string("?");
        std::string const pvpName = pvp ? BotTacticsPremade::Name(cls, pvp - 1) : std::string("none");
        handler->PSendSysMessage(
            "{} lvl {}: talent groups {} active {} -> mode {} | group 1 premade {} '{}' (built at lvl {}, tree {}) | "
            "group 0 premade {} '{}' | active talents {} glyphs [{}] | eligible {} pinned {} need {}",
            bot->GetName(), bot->GetLevel(), bot->GetSpecsCount(), bot->GetActiveSpec() + 1,
            PvpLoadout::ModeName(PvpLoadout::Current(bot)), int32(pvp) - 1, pvpName,
            setting(PlayerbotFactory::PVP_SET_LEVEL), int32(setting(PlayerbotFactory::PVP_SET_TREE)) - 1,
            int32(stored) - 1, pveName, PvpLoadout::PointsText(bot), PvpLoadout::GlyphText(bot),
            PvpLoadout::Eligible(bot), PvpLoadout::Pinned(bot->GetGUID()),
            PvpLoadout::NeedReason(bot) ? PvpLoadout::NeedReason(bot) : "none");
        return true;
    }
};

// PvP loadout triggers (PvpLoadout.h): queue joins and logins are tracked, battleground / arena entry switches at once.
class BotTacticsPvpLoadoutPlayer : public PlayerScript
{
public:
    BotTacticsPvpLoadoutPlayer()
        : PlayerScript("BotTacticsPvpLoadoutPlayer",
                       {PLAYERHOOK_ON_LOGIN, PLAYERHOOK_ON_PLAYER_JOIN_BG, PLAYERHOOK_ON_PLAYER_JOIN_ARENA})
    {
    }

    void OnPlayerLogin(Player* player) override { PvpLoadout::OnLogin(player); }

    void OnPlayerJoinBG(Player* player) override
    {
        if (PvpLoadout::Cfg().triggerBg && PvpLoadout::Eligible(player))
            PvpLoadout::Track(player, "bg queue");
    }

    void OnPlayerJoinArena(Player* player) override
    {
        if (PvpLoadout::Cfg().triggerArena && PvpLoadout::Eligible(player))
            PvpLoadout::Track(player, "arena queue");
    }
};

class BotTacticsPvpLoadoutBg : public AllBattlegroundScript
{
public:
    BotTacticsPvpLoadoutBg()
        : AllBattlegroundScript("BotTacticsPvpLoadoutBg", {ALLBATTLEGROUNDHOOK_ON_BATTLEGROUND_BEFORE_ADD_PLAYER,
                                                           ALLBATTLEGROUNDHOOK_ON_BATTLEGROUND_REMOVE_PLAYER_AT_LEAVE})
    {
    }

    // Map thread of the entering bot.
    void OnBattlegroundBeforeAddPlayer(Battleground* bg, Player* player) override
    {
        PvpLoadout::OnEnterBattleground(bg, player);
    }

    void OnBattlegroundRemovePlayerAtLeave(Battleground* /*bg*/, Player* player) override
    {
        if (PvpLoadout::IsBotPlayer(player) && PvpLoadout::Current(player) == PvpLoadout::Mode::PvP)
            PvpLoadout::Track(player, "bg left", PvpLoadout::Cfg().restoreDelayMs);
    }
};

// Stage 3a brain world model: every player cast feeds the seen-cast enemy cooldown tracker (a hash lookup for spells
// it does not track).
class BotTacticsBrainSeenPlayer : public PlayerScript
{
public:
    BotTacticsBrainSeenPlayer() : PlayerScript("BotTacticsBrainSeenPlayer", {PLAYERHOOK_ON_SPELL_CAST}) {}

    void OnPlayerSpellCast(Player* player, Spell* spell, bool /*skipCheck*/) override
    {
        if (spell && spell->GetSpellInfo())
            Brain::OnSpellCast(player, spell->GetSpellInfo()->Id);
    }

};

void AddSC_bot_tactics_module()
{
    new BotTacticsBrainSeenPlayer();
    new BotTacticsWorld();
    new BotTacticsCommand();
    new BotTacticsPvpLoadoutPlayer();
    new BotTacticsPvpLoadoutBg();
}

// Stage 1 PvP brain (header-only implementation, compiled in this translation unit).
#include "brain/BrainImpl.h"
