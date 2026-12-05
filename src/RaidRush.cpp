/*
 * mod-bot-tactics - raid rush (owner 2026-11-24): "we need our proper script on top of [Dungeon Clear] which says:
 * now we are doing our stuff". Dungeon Clear holds the tank between pulls until every member is near, rested and
 * buffed; in a raid that meant minutes per pull ("Waiting on X, Y, Z (out of range)").
 *
 * While a Dungeon Clear run is active and not paused (its "dungeon clear party tank" value is set) on a raid map, and
 * nobody of the group on that map is in combat, every second:
 *   1. a bot more than TeleportYd from the tank (or on another floor out of its sight) is teleported to the tank;
 *   2. a dead bot is resurrected at the tank;
 *   3. every member (bots and the real player) is set to full health and mana, pets too: no resting, no drinking;
 *   4. missing raid buffs of the classes present in the raid are applied directly (Fortitude, Wild, Kings,
 *      Intellect, Spirit, Shadow Protection): no buff round;
 *   5. if the tank has not moved for NudgeSecs, it is sent at the nearest enemy ("attack anything").
 * Dungeon Clear keeps the pathing and pulling; its readiness gate simply passes as soon as a fight ends.
 * Runs on WorldScript::OnUpdate (never concurrent with map updates). Skipped on transports / vehicles (gunship).
 * Config: BotTactics.RaidRush.Enable (1), .TeleportYd (35), .NudgeSecs (10).
 */

#include "AiObjectContext.h"
#include "Config.h"
#include "Group.h"
#include "Log.h"
#include "Map.h"
#include "ObjectAccessor.h"
#include "Pet.h"
#include "Player.h"
#include "Playerbots.h"
#include "ScriptMgr.h"
#include "SharedDefines.h"
#include "Timer.h"
#include <array>
#include <cmath>
#include <unordered_map>
#include <vector>

namespace
{
    struct RaidBuff
    {
        uint8 cls;          // class that would cast it
        uint32 apply;       // the raid version we apply
        uint32 alt[3];      // other spells that already count as having it (single-target / Dalaran versions)
    };

    RaidBuff const RAID_BUFFS[] = {
        {CLASS_PRIEST, 48162, {48161, 0, 0}},          // Prayer of Fortitude / Power Word: Fortitude
        {CLASS_DRUID, 48470, {48469, 0, 0}},           // Gift of the Wild / Mark of the Wild
        {CLASS_PALADIN, 25898, {20217, 0, 0}},         // Greater Blessing of Kings / Blessing of Kings
        {CLASS_MAGE, 43002, {42995, 61316, 61024}},    // Arcane Brilliance / Intellect / Dalaran versions
        {CLASS_PRIEST, 48074, {48073, 0, 0}},          // Prayer of Spirit / Divine Spirit
        {CLASS_PRIEST, 48170, {48169, 0, 0}},          // Prayer of Shadow Protection / Shadow Protection
    };

    struct TankWatch
    {
        float x = 0, y = 0, z = 0;
        uint32 stillMs = 0;
        uint32 lastLogMs = 0;
    };
    std::unordered_map<ObjectGuid, TankWatch> g_tanks;  // real player -> tank watch (world thread only)

    Player* DcTank(Group* group, Player* real)
    {
        for (GroupReference* ref = group->GetFirstMember(); ref; ref = ref->next())
        {
            Player* m = ref->GetSource();
            if (!m || m->GetMap() != real->GetMap())
                continue;
            PlayerbotAI* ai = GET_PLAYERBOT_AI(m);
            if (!ai)
                continue;
            // Resolves to null while the run is off or paused (Dungeon Clear's own follow gate).
            if (Value<Player*>* v = ai->GetAiObjectContext()->GetValue<Player*>("dungeon clear party tank"))
                return v->Get();
            return nullptr;
        }
        return nullptr;
    }

    void Restore(Player* p)
    {
        if (!p->IsAlive())
            return;
        if (p->GetHealth() < p->GetMaxHealth())
            p->SetFullHealth();
        if (p->getPowerType() == POWER_MANA && p->GetPower(POWER_MANA) < p->GetMaxPower(POWER_MANA))
            p->SetPower(POWER_MANA, p->GetMaxPower(POWER_MANA));
        if (Pet* pet = p->GetPet())
            if (pet->IsAlive() && pet->GetHealth() < pet->GetMaxHealth())
                pet->SetFullHealth();
    }
}

class RaidRushWorldScript : public WorldScript
{
public:
    RaidRushWorldScript() : WorldScript("bot_tactics_raid_rush", { WORLDHOOK_ON_UPDATE }) {}

    void OnUpdate(uint32 diff) override
    {
        _tick += diff;
        if (_tick < 1000)
            return;
        uint32 const step = _tick;
        _tick = 0;
        if (!sConfigMgr->GetOption<bool>("BotTactics.RaidRush.Enable", false))
            return;
        float const teleportYd = sConfigMgr->GetOption<float>("BotTactics.RaidRush.TeleportYd", 35.0f);
        uint32 const nudgeMs = sConfigMgr->GetOption<uint32>("BotTactics.RaidRush.NudgeSecs", 10) * IN_MILLISECONDS;
        uint32 const now = getMSTime();

        for (auto const& [guid, real] : ObjectAccessor::GetPlayers())
        {
            if (!real || !real->IsInWorld() || (GET_PLAYERBOT_AI(real) && !IsSelfBot(real)) || !real->GetMap() || !real->GetMap()->IsRaid())
                continue;
            Group* group = real->GetGroup();
            if (!group || !group->isRaidGroup())
                continue;
            Player* tank = DcTank(group, real);
            if (!tank || !tank->IsInWorld() || !tank->IsAlive() || tank->GetMap() != real->GetMap() ||
                tank->GetTransport() || tank->GetVehicle() || tank->IsBeingTeleported())
            {
                g_tanks.erase(real->GetGUID());
                continue;
            }

            // Out of combat only: the whole group on this map.
            bool fighting = false;
            std::vector<Player*> members;
            std::array<bool, MAX_CLASSES> classes{};
            for (GroupReference* ref = group->GetFirstMember(); ref; ref = ref->next())
            {
                Player* m = ref->GetSource();
                if (!m || !m->IsInWorld() || m->GetMap() != real->GetMap())
                    continue;
                if (m->IsAlive() && m->IsInCombat())
                    fighting = true;
                members.push_back(m);
                if (m->getClass() < MAX_CLASSES)
                    classes[m->getClass()] = true;
            }
            TankWatch& tw = g_tanks[real->GetGUID()];
            if (fighting)
            {
                tw.stillMs = 0;
                continue;
            }

            uint32 moved = 0, rezzed = 0;
            for (Player* m : members)
            {
                bool const bot = GET_PLAYERBOT_AI(m) != nullptr && !IsSelfBot(m);
                if (bot && m != tank && !m->GetTransport() && !m->GetVehicle() && !m->IsBeingTeleported())
                {
                    if (!m->IsAlive())
                    {
                        m->ResurrectPlayer(1.0f);
                        m->SpawnCorpseBones();
                        m->NearTeleportTo(tank->GetPositionX(), tank->GetPositionY(), tank->GetPositionZ(),
                                          tank->GetOrientation());
                        ++rezzed;
                    }
                    else
                    {
                        float const d = m->GetExactDist(tank);
                        bool const otherFloor = std::fabs(m->GetPositionZ() - tank->GetPositionZ()) > 8.0f &&
                                                !m->IsWithinLOSInMap(tank);
                        if (d > teleportYd || otherFloor)
                        {
                            m->NearTeleportTo(tank->GetPositionX(), tank->GetPositionY(), tank->GetPositionZ(),
                                              tank->GetOrientation());
                            ++moved;
                        }
                    }
                }
                if (!m->IsAlive())
                    continue;
                Restore(m);
                for (RaidBuff const& b : RAID_BUFFS)
                {
                    if (!classes[b.cls] || m->HasAura(b.apply))
                        continue;
                    bool has = false;
                    for (uint32 alt : b.alt)
                        if (alt && m->HasAura(alt))
                            has = true;
                    if (!has)
                        m->AddAura(b.apply, m);
                }
            }

            // Stuck tank: no fight and no movement for nudgeMs -> attack the nearest enemy.
            float const dx = tank->GetPositionX() - tw.x, dy = tank->GetPositionY() - tw.y;
            if (dx * dx + dy * dy > 9.0f)
            {
                tw.x = tank->GetPositionX();
                tw.y = tank->GetPositionY();
                tw.z = tank->GetPositionZ();
                tw.stillMs = 0;
            }
            else
                tw.stillMs += step;
            bool nudged = false;
            if (nudgeMs && tw.stillMs >= nudgeMs)
            {
                tw.stillMs = 0;
                if (PlayerbotAI* tai = GET_PLAYERBOT_AI(tank))
                    nudged = tai->DoSpecificAction("attack anything", Event(), true);
            }

            if ((moved || rezzed || nudged) && getMSTimeDiff(tw.lastLogMs, now) >= 5000)
            {
                tw.lastLogMs = now;
                LOG_INFO("module", "[RaidRush] {} map {}: tank {} - teleported {}, resurrected {}{}", real->GetName(),
                         real->GetMapId(), tank->GetName(), moved, rezzed, nudged ? ", tank nudged" : "");
            }
        }
    }

private:
    uint32 _tick = 0;
};

void AddSC_bot_tactics_raid_rush()
{
    new RaidRushWorldScript();
}
