/*
 * mod-bot-tactics - raid log (owner 2026-11-26: "record my raid fights all the time" - the client combat log stops at
 * every relog, so wipes could not be read afterwards).
 *
 * For every player inside a dungeon / raid map the server keeps the last Hits damage events it took (time, source,
 * spell or "melee", final damage after absorbs, health left). When such a player dies, those hits are written as one
 * death recap block to LogsDir/raidlog/raid_<yyyy-mm-dd>.log. Bots and the real player alike.
 *
 * Spell attribution: the Modify*Damage hooks see the spell, OnDamage sees the final amount; both run in the same
 * call chain on the same thread, so the spell of the last Modify call for that attacker / victim pair names the hit.
 *
 *   BotTactics.RaidLog.Enable = 1
 *   BotTactics.RaidLog.Hits   = 10
 */

#include "Config.h"
#include "Log.h"
#include "Map.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "SpellInfo.h"
#include "Unit.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>

namespace
{
    struct RlHit
    {
        std::string when;
        std::string source;
        std::string spell;
        uint32 amount = 0;
        uint32 hpAfter = 0;
        uint32 hpMax = 0;
    };

    bool rlEnable = true;
    uint32 rlHits = 10;
    std::mutex rlLock;
    std::unordered_map<uint64, std::deque<RlHit>> rlRing;  // victim guid -> last hits

    thread_local Unit const* tlAttacker = nullptr;
    thread_local Unit const* tlVictim = nullptr;
    thread_local std::string tlSpell;

    std::string RlNow(bool dateOnly)
    {
        auto now = std::chrono::system_clock::now();
        std::time_t t = std::chrono::system_clock::to_time_t(now);
        std::tm tm{};
#ifdef _WIN32
        localtime_s(&tm, &t);
#else
        localtime_r(&t, &tm);
#endif
        std::ostringstream o;
        if (dateOnly)
            o << std::put_time(&tm, "%Y-%m-%d");
        else
        {
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
            o << std::put_time(&tm, "%H:%M:%S") << '.' << std::setw(3) << std::setfill('0') << ms;
        }
        return o.str();
    }

    bool RlTracked(Unit const* victim)
    {
        if (!rlEnable || !victim || !victim->IsPlayer())
            return false;
        Map const* m = victim->GetMap();
        return m && m->IsDungeon();
    }

    void RlNote(Unit const* attacker, Unit const* victim, std::string spell)
    {
        tlAttacker = attacker;
        tlVictim = victim;
        tlSpell = std::move(spell);
    }

    void RlWriteRecap(Player* p, Unit* killer)
    {
        std::deque<RlHit> hits;
        {
            std::lock_guard<std::mutex> g(rlLock);
            auto it = rlRing.find(p->GetGUID().GetRawValue());
            if (it != rlRing.end())
            {
                hits.swap(it->second);
                rlRing.erase(it);
            }
        }
        std::string dir = sConfigMgr->GetOption<std::string>("LogsDir", ".");
        if (!dir.empty() && dir.back() != '/' && dir.back() != '\\')
            dir += '/';
        dir += "raidlog";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        std::ostringstream o;
        Map const* m = p->GetMap();
        o << RlNow(false) << " DEATH " << p->GetName() << " (" << (m ? m->GetMapName() : "?") << ", map "
          << p->GetMapId() << ") killed by " << (killer ? killer->GetName() : std::string("?")) << "\n";
        for (RlHit const& h : hits)
            o << "    " << h.when << "  " << std::setw(7) << h.amount << "  " << h.source << " : " << h.spell
              << "  -> " << h.hpAfter << "/" << h.hpMax << "\n";
        std::lock_guard<std::mutex> g(rlLock);
        std::ofstream f(dir + "/raid_" + RlNow(true) + ".log", std::ios::out | std::ios::app);
        f << o.str();
    }
}

class BotTacticsRaidLogUnit : public UnitScript
{
public:
    BotTacticsRaidLogUnit()
        : UnitScript("BotTacticsRaidLogUnit", true,
                     {UNITHOOK_ON_DAMAGE, UNITHOOK_MODIFY_PERIODIC_DAMAGE_AURAS_TICK, UNITHOOK_MODIFY_MELEE_DAMAGE,
                      UNITHOOK_MODIFY_SPELL_DAMAGE_TAKEN, UNITHOOK_ON_UNIT_DEATH})
    {
    }

    void ModifyPeriodicDamageAurasTick(Unit* target, Unit* attacker, uint32& /*damage*/, SpellInfo const* si) override
    {
        if (RlTracked(target))
            RlNote(attacker, target, si ? std::string(si->SpellName[0]) + " (tick)" : std::string("tick"));
    }

    void ModifyMeleeDamage(Unit* target, Unit* attacker, uint32& /*damage*/) override
    {
        if (RlTracked(target))
            RlNote(attacker, target, "melee");
    }

    void ModifySpellDamageTaken(Unit* target, Unit* attacker, int32& /*damage*/, SpellInfo const* si) override
    {
        if (RlTracked(target))
            RlNote(attacker, target, si ? std::string(si->SpellName[0]) : std::string("spell"));
    }

    void OnDamage(Unit* attacker, Unit* victim, uint32& damage) override
    {
        if (!damage || !RlTracked(victim))
            return;
        RlHit h;
        h.when = RlNow(false);
        h.source = attacker ? attacker->GetName() : std::string("?");
        h.spell = (tlAttacker == attacker && tlVictim == victim && !tlSpell.empty()) ? tlSpell : std::string("?");
        tlAttacker = nullptr;
        tlVictim = nullptr;
        tlSpell.clear();
        h.amount = damage;
        h.hpMax = victim->GetMaxHealth();
        h.hpAfter = victim->GetHealth() > damage ? victim->GetHealth() - damage : 0;
        std::lock_guard<std::mutex> g(rlLock);
        std::deque<RlHit>& q = rlRing[victim->GetGUID().GetRawValue()];
        q.push_back(std::move(h));
        while (q.size() > rlHits)
            q.pop_front();
    }

    void OnUnitDeath(Unit* unit, Unit* killer) override
    {
        if (!RlTracked(unit))
            return;
        if (Player* p = unit->ToPlayer())
            RlWriteRecap(p, killer);
    }
};

class BotTacticsRaidLogWorld : public WorldScript
{
public:
    BotTacticsRaidLogWorld() : WorldScript("BotTacticsRaidLogWorld", {WORLDHOOK_ON_AFTER_CONFIG_LOAD}) {}

    void OnAfterConfigLoad(bool /*reload*/) override
    {
        rlEnable = sConfigMgr->GetOption<bool>("BotTactics.RaidLog.Enable", true, false);
        rlHits = std::clamp<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.RaidLog.Hits", 10, false), 1, 50);
    }
};

void AddSC_bot_tactics_raid_log()
{
    new BotTacticsRaidLogUnit();
    new BotTacticsRaidLogWorld();
}
