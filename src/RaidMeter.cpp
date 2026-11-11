/*
 * mod-bot-tactics - raid meter: a tiny damage / healing meter per group and boss encounter for BotChat.lua
 * (raid chatter: bots talk about the fight, their own and the others' DPS / HPS after a pull).
 *
 *   - Pull: the first damage between a member of a group (player, or its pet / totem / guardian) and a dungeon
 *     boss (CREATURE_FLAG_EXTRA_DUNGEON_BOSS or a boss-flagged creature) inside a dungeon / raid map, if a real
 *     player (or a self-bot) of that group is in the same instance. One encounter per group at a time.
 *   - While it runs: every damage done by a member (capped at the victim's health, i.e. no overkill) and every
 *     effective heal (no overheal, Unit::DealHeal gain) done by a member is counted for that member. Deaths of
 *     members are listed in order.
 *   - End: "kill" when the boss dies (OnUnitDeath); otherwise when nobody in the group dealt or took damage or
 *     healed for IdleEndSec and the boss is no longer in combat (world thread check): "wipe" when at least
 *     WipePct % of the members died during the fight, else "reset" (boss evaded / the fight was dropped).
 *     A hard cap of MaxFightMin minutes ends any encounter.
 *   - Output: one JSON line per pull and per end in BotTactics.RaidMeter.File (relative to the worldserver
 *     working directory; default botchat_llm/raid_meter.jsonl; the file starts over past 256 KB, the Lua reader
 *     handles that). Lines are queued under a mutex in the map threads and written by the world thread.
 *
 * Per-hit cost outside dungeons: one map pointer + IsDungeon() check. Inside dungeons: owner lookup + group
 * pointer, then a short mutex-protected hash lookup (only while that group has an encounter, or the victim /
 * attacker is a boss).
 *
 *   BotTactics.RaidMeter.Enable      = 1
 *   BotTactics.RaidMeter.File        = "botchat_llm/raid_meter.jsonl"
 *   BotTactics.RaidMeter.IdleEndSec  = 10
 *   BotTactics.RaidMeter.MinFightSec = 5      # shorter fights (one-shot bosses, misclicks) are not reported
 *   BotTactics.RaidMeter.WipePct     = 60
 *   BotTactics.RaidMeter.MaxFightMin = 20
 *   BotTactics.RaidMeter.RaidOnly    = 0      # 1 = raid groups only (5-man party dungeons are skipped)
 *
 * GM command: .raidmeter  (prints the running encounters)
 */

#include "Chat.h"
#include "CommandScript.h"
#include "Config.h"
#include "Creature.h"
#include "GameTime.h"
#include "Group.h"
#include "Log.h"
#include "Map.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "SharedDefines.h"
#include "Unit.h"

#include "PlayerbotAI.h"
#include "Playerbots.h"

#include <algorithm>
#include <atomic>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

using namespace Acore::ChatCommands;

namespace
{
    struct MeterCfg
    {
        bool enable = true;
        std::string file = "botchat_llm/raid_meter.jsonl";
        uint32 idleEndMs = 10000;
        uint32 minFightMs = 5000;
        uint32 wipePct = 60;
        uint32 maxFightMs = 20 * 60 * 1000;
        bool raidOnly = false;
    };

    struct MeterRow
    {
        std::string name;
        uint8 cls = 0;
        uint64 dmg = 0;
        uint64 heal = 0;
        uint64 taken = 0;
    };

    struct Encounter
    {
        uint64 groupKey = 0;
        bool raid = false;
        uint32 mapId = 0;
        uint32 instanceId = 0;
        std::string mapName;
        ObjectGuid boss;
        uint32 bossEntry = 0;
        std::string bossName;
        ObjectGuid anchor;         // a real player of the group in the instance (world-thread lookups)
        uint32 startMs = 0;
        uint32 lastMs = 0;
        uint32 memberCount = 0;
        std::vector<std::string> members;
        std::unordered_map<uint64, MeterRow> rows;
        std::vector<std::string> deaths;
        bool ended = false;
        std::string result;
        uint32 endMs = 0;
    };

    MeterCfg cfg;
    std::atomic<bool> g_on{true};
    std::mutex g_mx;                                  // guards g_enc and g_out (map threads + world thread)
    std::unordered_map<uint64, Encounter> g_enc;      // key: group guid raw value
    std::vector<std::string> g_out;                   // queued JSON lines

    uint32 NowMs() { return GameTime::GetGameTimeMS().count(); }

    char const* ClassName(uint8 c)
    {
        static char const* const names[] = {"?",            "Warrior", "Paladin", "Hunter",  "Rogue", "Priest",
                                            "Death Knight", "Shaman",  "Mage",    "Warlock", "?",     "Druid"};
        return c < 12 ? names[c] : "?";
    }

    std::string Esc(std::string const& s)
    {
        std::string o;
        o.reserve(s.size() + 2);
        for (char ch : s)
        {
            if (ch == '"' || ch == '\\')
            {
                o += '\\';
                o += ch;
            }
            else if (uint8(ch) < 0x20)
                o += ' ';
            else
                o += ch;
        }
        return o;
    }

    bool IsHuman(Player* p) { return p && p->GetSession() && (IsRealPlayer(p) || IsSelfBot(p)); }

    bool IsBossUnit(Unit* u)
    {
        if (!u || u->GetTypeId() != TYPEID_UNIT)
            return false;
        Creature* c = u->ToCreature();
        if (!c || c->IsPet() || c->IsTotem() || c->IsGuardian() || c->GetOwnerGUID().IsPlayer())
            return false;
        return c->IsDungeonBoss() || c->isWorldBoss();
    }

    // the player behind a unit (itself, or the owner / charmer of a pet, totem, guardian)
    Player* PlayerOf(Unit* u)
    {
        if (!u)
            return nullptr;
        if (u->GetTypeId() == TYPEID_PLAYER)
            return u->ToPlayer();
        if (u->GetCharmerOrOwnerGUID().IsEmpty())
            return nullptr;
        return u->GetCharmerOrOwnerPlayerOrPlayerItself();
    }

    bool MapOk(Map* m) { return m && m->IsDungeon() && (!cfg.raidOnly || m->IsRaid()); }

    std::string Members(std::vector<std::string> const& v)
    {
        std::string s = "[";
        for (size_t i = 0; i < v.size(); ++i)
        {
            if (i)
                s += ',';
            s += '"' + Esc(v[i]) + '"';
        }
        return s + "]";
    }

    std::string Head(Encounter const& e, char const* type)
    {
        return Acore::StringFormat("{{\"type\":\"{}\",\"t\":{},\"group\":{},\"raid\":{},\"mapId\":{},\"instanceId\":{},"
                                   "\"map\":\"{}\",\"boss\":\"{}\",\"bossEntry\":{},\"members\":{}",
                                   type, uint64(time(nullptr)), e.groupKey, e.raid ? "true" : "false", e.mapId,
                                   e.instanceId, Esc(e.mapName), Esc(e.bossName), e.bossEntry, Members(e.members));
    }

    // g_mx held
    void StartEncounter(Player* p, Group* g, Creature* boss, Map* map)
    {
        uint64 key = g->GetGUID().GetRawValue();
        auto it = g_enc.find(key);
        if (it != g_enc.end() && !it->second.ended)
            return;
        // a real player of this group must be in this instance (random-bot dungeon groups are not tracked)
        ObjectGuid anchor;
        std::vector<std::string> members;
        for (GroupReference* ref = g->GetFirstMember(); ref; ref = ref->next())
        {
            Player* m = ref->GetSource();
            if (!m || m->GetMap() != map)
                continue;
            members.push_back(m->GetName());
            if (anchor.IsEmpty() && IsHuman(m))
                anchor = m->GetGUID();
        }
        if (anchor.IsEmpty())
            return;
        Encounter e;
        e.groupKey = key;
        e.raid = g->isRaidGroup();
        e.mapId = map->GetId();
        e.instanceId = map->GetInstanceId();
        e.mapName = map->GetMapName() ? map->GetMapName() : "";
        e.boss = boss->GetGUID();
        e.bossEntry = boss->GetEntry();
        e.bossName = boss->GetName();
        e.anchor = anchor;
        e.startMs = e.lastMs = NowMs();
        e.memberCount = uint32(members.size());
        e.members = std::move(members);
        g_out.push_back(Head(e, "pull") + Acore::StringFormat(",\"puller\":\"{}\"}}", Esc(p->GetName())));
        g_enc[key] = std::move(e);
    }

    // g_mx held
    void Finish(Encounter& e, char const* result, uint32 endMs)
    {
        e.ended = true;
        e.result = result;
        e.endMs = endMs;
        uint32 durMs = endMs > e.startMs ? endMs - e.startMs : 0;
        if (durMs < cfg.minFightMs)
            return;
        double sec = std::max(1.0, durMs / 1000.0);
        std::vector<MeterRow const*> rows;
        for (auto const& kv : e.rows)
            rows.push_back(&kv.second);
        std::sort(rows.begin(), rows.end(), [](MeterRow const* a, MeterRow const* b) { return a->dmg > b->dmg; });
        uint64 totalDmg = 0, totalHeal = 0;
        std::string arr = "[";
        for (size_t i = 0; i < rows.size(); ++i)
        {
            MeterRow const* r = rows[i];
            totalDmg += r->dmg;
            totalHeal += r->heal;
            if (i)
                arr += ',';
            arr += Acore::StringFormat("{{\"name\":\"{}\",\"class\":\"{}\",\"dmg\":{},\"heal\":{},\"taken\":{},"
                                       "\"dps\":{},\"hps\":{}}}",
                                       Esc(r->name), ClassName(r->cls), r->dmg, r->heal, r->taken,
                                       uint64(r->dmg / sec + 0.5), uint64(r->heal / sec + 0.5));
        }
        arr += "]";
        g_out.push_back(Head(e, "end") +
                        Acore::StringFormat(",\"result\":\"{}\",\"durationSec\":{},\"totalDmg\":{},\"totalHeal\":{},"
                                            "\"deaths\":{},\"players\":{}}}",
                                            result, uint64(sec + 0.5), totalDmg, totalHeal, Members(e.deaths), arr));
    }

    MeterRow& Row(Encounter& e, Player* p)
    {
        MeterRow& r = e.rows[p->GetGUID().GetRawValue()];
        if (r.name.empty())
        {
            r.name = p->GetName();
            r.cls = p->getClass();
        }
        return r;
    }

    void OnDamageHit(Unit* attacker, Unit* victim, uint32 damage)
    {
        if (!g_on.load(std::memory_order_relaxed) || !victim)
            return;
        Map* map = victim->GetMap();
        if (!MapOk(map))
            return;
        Player* src = PlayerOf(attacker);
        Player* dst = victim->GetTypeId() == TYPEID_PLAYER ? victim->ToPlayer() : nullptr;
        Group* g = src ? src->GetGroup() : nullptr;
        Group* gv = dst ? dst->GetGroup() : nullptr;
        if (!g && !gv)
            return;
        uint32 dealt = std::min<uint32>(damage, victim->GetHealth());
        uint32 t = NowMs();
        std::lock_guard<std::mutex> lock(g_mx);
        if (g && src != victim)
        {
            auto it = g_enc.find(g->GetGUID().GetRawValue());
            if (it == g_enc.end() || it->second.ended)
            {
                if (!dst && IsBossUnit(victim) && damage)
                    StartEncounter(src, g, victim->ToCreature(), map);
                it = g_enc.find(g->GetGUID().GetRawValue());
            }
            if (it != g_enc.end() && !it->second.ended && it->second.instanceId == map->GetInstanceId())
            {
                if (!dst || !dst->IsInSameRaidWith(src))   // no friendly fire / self damage in the meter
                    Row(it->second, src).dmg += dealt;
                it->second.lastMs = t;
            }
        }
        if (gv)
        {
            auto it = g_enc.find(gv->GetGUID().GetRawValue());
            if ((it == g_enc.end() || it->second.ended) && IsBossUnit(attacker))
            {
                StartEncounter(dst, gv, attacker->ToCreature(), map);
                it = g_enc.find(gv->GetGUID().GetRawValue());
            }
            if (it != g_enc.end() && !it->second.ended && it->second.instanceId == map->GetInstanceId())
            {
                Row(it->second, dst).taken += dealt;
                it->second.lastMs = t;
            }
        }
    }

    void OnHealHit(Unit* healer, Unit* target, uint32 gain)
    {
        if (!gain || !g_on.load(std::memory_order_relaxed) || !target)
            return;
        Map* map = target->GetMap();
        if (!MapOk(map))
            return;
        Player* src = PlayerOf(healer);
        Group* g = src ? src->GetGroup() : nullptr;
        if (!g)
            return;
        std::lock_guard<std::mutex> lock(g_mx);
        auto it = g_enc.find(g->GetGUID().GetRawValue());
        if (it == g_enc.end() || it->second.ended || it->second.instanceId != map->GetInstanceId())
            return;
        Row(it->second, src).heal += gain;
        it->second.lastMs = NowMs();
    }

    void OnDeath(Unit* unit)
    {
        if (!g_on.load(std::memory_order_relaxed) || !unit)
            return;
        Map* map = unit->GetMap();
        if (!MapOk(map))
            return;
        if (unit->GetTypeId() == TYPEID_PLAYER)
        {
            Player* p = unit->ToPlayer();
            Group* g = p->GetGroup();
            if (!g)
                return;
            std::lock_guard<std::mutex> lock(g_mx);
            auto it = g_enc.find(g->GetGUID().GetRawValue());
            if (it != g_enc.end() && !it->second.ended)
            {
                it->second.deaths.push_back(p->GetName());
                it->second.lastMs = NowMs();
            }
            return;
        }
        if (!IsBossUnit(unit))
            return;
        ObjectGuid guid = unit->GetGUID();
        std::lock_guard<std::mutex> lock(g_mx);
        for (auto& kv : g_enc)
            if (!kv.second.ended && kv.second.boss == guid)
                Finish(kv.second, "kill", NowMs());
    }

    void WriteLines(std::vector<std::string> const& lines)
    {
        if (cfg.file.empty() || lines.empty())
            return;
        static bool warned = false;
        std::error_code ec;
        uintmax_t size = std::filesystem::file_size(cfg.file, ec);
        bool const restart = !ec && size > 256 * 1024;
        std::ofstream f(cfg.file, restart ? (std::ios::out | std::ios::trunc) : (std::ios::out | std::ios::app));
        if (!f)
        {
            if (!warned)
                LOG_ERROR("module", "[RaidMeter] cannot write {}", cfg.file);
            warned = true;
            return;
        }
        for (auto const& l : lines)
            f << l << '\n';
    }

    // world thread (map threads idle): idle ends, cleanup, file output
    void Tick()
    {
        std::vector<std::string> out;
        {
            std::lock_guard<std::mutex> lock(g_mx);
            uint32 t = NowMs();
            for (auto it = g_enc.begin(); it != g_enc.end();)
            {
                Encounter& e = it->second;
                if (e.ended)
                {
                    if (t - e.endMs > 30000)   // ended ones linger 30 s for the .raidmeter status
                    {
                        it = g_enc.erase(it);
                        continue;
                    }
                    ++it;
                    continue;
                }
                bool const hardCap = t - e.startMs > cfg.maxFightMs;
                if (hardCap || t - e.lastMs > cfg.idleEndMs)
                {
                    bool bossBusy = false;
                    bool bossDead = false;
                    if (!hardCap)
                        if (Player* a = ObjectAccessor::FindPlayer(e.anchor))
                            if (a->IsInWorld() && a->GetMap() && a->GetMap()->GetInstanceId() == e.instanceId)
                                if (Creature* b = ObjectAccessor::GetCreature(*a, e.boss))
                                {
                                    bossDead = !b->IsAlive();
                                    bossBusy = b->IsAlive() && b->IsInCombat();
                                }
                    if (bossBusy && t - e.lastMs < 60000)
                    {
                        ++it;
                        continue;
                    }
                    char const* res = "reset";
                    if (bossDead)
                        res = "kill";
                    else if (e.memberCount && e.deaths.size() * 100 >= e.memberCount * cfg.wipePct)
                        res = "wipe";
                    Finish(e, res, e.lastMs);
                }
                ++it;
            }
            out.swap(g_out);
        }
        WriteLines(out);
    }

    void LoadCfg()
    {
        cfg.enable = sConfigMgr->GetOption<bool>("BotTactics.RaidMeter.Enable", true);
        cfg.file = sConfigMgr->GetOption<std::string>("BotTactics.RaidMeter.File", "botchat_llm/raid_meter.jsonl");
        cfg.idleEndMs = std::max<uint32>(3, sConfigMgr->GetOption<uint32>("BotTactics.RaidMeter.IdleEndSec", 10)) * 1000;
        cfg.minFightMs = sConfigMgr->GetOption<uint32>("BotTactics.RaidMeter.MinFightSec", 5) * 1000;
        cfg.wipePct = std::clamp<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.RaidMeter.WipePct", 60), 1, 100);
        cfg.maxFightMs = std::max<uint32>(1, sConfigMgr->GetOption<uint32>("BotTactics.RaidMeter.MaxFightMin", 20)) * 60000;
        cfg.raidOnly = sConfigMgr->GetOption<bool>("BotTactics.RaidMeter.RaidOnly", false);
        g_on.store(cfg.enable);
        if (!cfg.enable)
        {
            std::lock_guard<std::mutex> lock(g_mx);
            g_enc.clear();
            g_out.clear();
        }
        LOG_INFO("module", "[RaidMeter] {} (file {}, idle end {} s)", cfg.enable ? "on" : "off", cfg.file,
                 cfg.idleEndMs / 1000);
    }
}

class BotTacticsRaidMeterUnit : public UnitScript
{
public:
    BotTacticsRaidMeterUnit()
        : UnitScript("BotTacticsRaidMeterUnit", true, {UNITHOOK_ON_DAMAGE, UNITHOOK_ON_HEAL, UNITHOOK_ON_UNIT_DEATH})
    {
    }

    void OnDamage(Unit* attacker, Unit* victim, uint32& damage) override { OnDamageHit(attacker, victim, damage); }
    void OnHeal(Unit* healer, Unit* reciever, uint32& gain) override { OnHealHit(healer, reciever, gain); }
    void OnUnitDeath(Unit* unit, Unit* /*killer*/) override { OnDeath(unit); }
};

class BotTacticsRaidMeterWorld : public WorldScript
{
public:
    BotTacticsRaidMeterWorld() : WorldScript("BotTacticsRaidMeterWorld", {WORLDHOOK_ON_UPDATE, WORLDHOOK_ON_AFTER_CONFIG_LOAD}) {}

    void OnAfterConfigLoad(bool /*reload*/) override { LoadCfg(); }

    void OnUpdate(uint32 diff) override
    {
        if (!g_on.load(std::memory_order_relaxed))
            return;
        _ms += diff;
        if (_ms < 500)
            return;
        _ms = 0;
        Tick();
    }

private:
    uint32 _ms = 0;
};

class BotTacticsRaidMeterCommand : public CommandScript
{
public:
    BotTacticsRaidMeterCommand() : CommandScript("BotTacticsRaidMeterCommand") {}

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable table = {{"raidmeter", HandleStatus, SEC_GAMEMASTER, Console::Yes}};
        return table;
    }

    static bool HandleStatus(ChatHandler* handler)
    {
        std::lock_guard<std::mutex> lock(g_mx);
        handler->PSendSysMessage("RaidMeter {}: {} encounter(s), file {}", g_on.load() ? "on" : "off", g_enc.size(),
                                 cfg.file);
        uint32 t = NowMs();
        for (auto const& kv : g_enc)
        {
            Encounter const& e = kv.second;
            uint64 dmg = 0, heal = 0;
            for (auto const& r : e.rows)
            {
                dmg += r.second.dmg;
                heal += r.second.heal;
            }
            handler->PSendSysMessage("  {} in {}: {} {} s, {} rows, dmg {}, heal {}, deaths {}", e.bossName, e.mapName,
                                     e.ended ? e.result : "running", ((e.ended ? e.endMs : t) - e.startMs) / 1000,
                                     e.rows.size(), dmg, heal, e.deaths.size());
        }
        return true;
    }
};

void AddSC_bot_tactics_raid_meter()
{
    new BotTacticsRaidMeterUnit();
    new BotTacticsRaidMeterWorld();
    new BotTacticsRaidMeterCommand();
}
