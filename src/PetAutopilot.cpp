/*
 * PetAutopilot (owner 2026-12-02: "make a command that will play for my pet - silence the healers or casters,
 * autoplay for my felhunter"). Not retail: 3.3.5 has no autocast for Spell Lock. A real player's felhunter, when the
 * player switched it on (".petauto on", saved as a player setting), does on its own:
 *   - Spell Lock: an enemy player's interruptible cast, about 0.35 s after it started (a fast human), in reach and
 *     sight of the pet. Priority: a heal > a crowd-control cast (Fear, Polymorph, Cyclone, Hex ...) > a cast of 1.5 s
 *     or longer. Channels (Penance, Tranquility, Mind Flay ...) count when they heal or control.
 *   - Devour Magic: a harmful magic crowd control (fear, polymorph, stun, silence, root, horror, sleep, charm) on the
 *     owner first, then on a party member in reach.
 *   - (owner: "behave like an independent bot") a heal / crowd control out of reach: the pet runs to the caster and locks
 *     it in reach; a party member under magic crowd control out of reach: it runs to them; otherwise it attacks the
 *     owner's target, without one the enemy hitting the owner / the party, else the nearest - never a target in
 *     breakable crowd control. Logged as [PetAuto].
 */

#include "Chat.h"
#include "CommandScript.h"
#include "Group.h"
#include "Log.h"
#include "Map.h"
#include "Pet.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "Spell.h"
#include "SpellAuras.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "Playerbots.h"
#include "Pvp/BtPvp.h"

#include <mutex>
#include <unordered_map>

using namespace Acore::ChatCommands;

namespace
{
    char const* const kSetting = "bt_petauto";
    constexpr uint32 PET_FELHUNTER = 417;
    constexpr uint32 TICK_MS = 250;
    constexpr uint32 REACT_MS = 350;
    constexpr uint64 CC_MECHANICS = (1ULL << MECHANIC_FEAR) | (1ULL << MECHANIC_POLYMORPH) | (1ULL << MECHANIC_STUN) |
                                    (1ULL << MECHANIC_SILENCE) | (1ULL << MECHANIC_ROOT) | (1ULL << MECHANIC_HORROR) |
                                    (1ULL << MECHANIC_SLEEP) | (1ULL << MECHANIC_CHARM) | (1ULL << MECHANIC_DISORIENTED) |
                                    (1ULL << MECHANIC_FREEZE) | (1ULL << MECHANIC_SAPPED);

    std::mutex g_mx;
    std::unordered_map<uint32, uint32> g_wait;  // player guid -> ms until the next look

    bool On(Player* p) { return p->GetPlayerSetting(kSetting, 0).value == 1; }

    uint32 HighestKnown(Pet* pet, std::initializer_list<uint32> ranks)
    {
        uint32 best = 0;
        for (uint32 id : ranks)
            if (pet->HasSpell(id))
                best = id;
        return best;
    }

    bool PetCast(Pet* pet, Unit* t, uint32 id)
    {
        SpellCastResult const r = pet->CastSpell(t, id, false);
        if (r != SPELL_CAST_OK)
        {
            LOG_INFO("module", "[PetAuto] {}: spell {} on {} failed (SpellCastResult {})", pet->GetName(), id, t->GetName(),
                     uint32(r));
            return false;
        }
        if (SpellInfo const* si = sSpellMgr->GetSpellInfo(id))
            if (!si->IsCooldownStartedOnEvent())
                pet->AddSpellCooldown(id, 0, 0);
        return true;
    }

    bool HealSpell(SpellInfo const* si)
    {
        return si->HasEffect(SPELL_EFFECT_HEAL) || si->HasAura(SPELL_AURA_PERIODIC_HEAL);
    }

    // a harmful magic crowd control on u that Devour Magic can take off
    bool MagicCc(Unit* u)
    {
        for (auto const& [id, app] : u->GetAppliedAuras())
        {
            Aura const* a = app->GetBase();
            SpellInfo const* si = a->GetSpellInfo();
            if (app->IsPositive() || si->Dispel != DISPEL_MAGIC)
                continue;
            if (si->GetAllEffectsMechanicMask() & CC_MECHANICS)
                return true;
        }
        return false;
    }

    // Spell Lock score of an enemy's current cast: 3 heal, 2 crowd control, 1 long cast, 0 nothing worth it
    int LockScore(Spell* sp)
    {
        SpellInfo const* si = sp->GetSpellInfo();
        bool const channel = si->IsChanneled();
        if (!channel)
        {
            if (!(si->InterruptFlags & SPELL_INTERRUPT_FLAG_INTERRUPT) || sp->GetCastTime() <= 0)
                return 0;
            int32 const left = sp->GetCastTimeRemaining();
            if (sp->GetCastTime() - left < int32(REACT_MS) || left < 150)
                return 0;
        }
        if (HealSpell(si))
            return 3;
        if (BtPvp::IsCcSpell(si))
            return 2;
        return (!channel && sp->GetCastTime() >= 1500) ? 1 : 0;
    }

    // (owner 2026-12-02: "it needs full autopilot - some targets are far away; behave like an independent bot") the pet
    // is sent like an attack order from the pet bar: it runs there and attacks / casts in reach
    void Send(Pet* pet, Unit* t)
    {
        CharmInfo* ci = pet->GetCharmInfo();
        if (!ci || !t || pet->GetVictim() == t)
            return;
        pet->ClearUnitState(UNIT_STATE_FOLLOW);
        if (pet->GetVictim())
            pet->AttackStop();
        ci->SetIsCommandAttack(true);
        ci->SetIsAtStay(false);
        ci->SetIsFollowing(false);
        ci->SetIsCommandFollow(false);
        ci->SetIsReturning(false);
        pet->AI()->AttackStart(t);
    }

    // a hostile player worth attacking: alive, attackable, not in crowd control that damage would break
    bool Fair(Player* p, Unit* t)
    {
        return t && t->IsAlive() && t->IsInWorld() && t->GetMap() == p->GetMap() && p->IsValidAttackTarget(t) &&
               !t->HasBreakableByDamageCrowdControlAura();
    }

    void Tick(Player* p)
    {
        Pet* pet = p->GetPet();
        if (!pet || !pet->IsAlive() || pet->GetEntry() != PET_FELHUNTER || !pet->IsInWorld() ||
            pet->HasUnitState(UNIT_STATE_CONTROLLED) || pet->IsNonMeleeSpellCast(false))
            return;
        if (!p->IsInCombat() && !pet->IsInCombat() && !p->InArena() && !p->duel)
            return;
        bool const silenced = pet->HasUnitFlag(UNIT_FLAG_SILENCED);

        std::vector<Player*> enemies;
        for (auto const& ref : p->GetMap()->GetPlayers())
            if (Player* e = ref.GetSource())
                if (e != p && e->IsAlive() && p->IsValidAttackTarget(e) && p->IsWithinDistInMap(e, 60.0f) &&
                    p->CanSeeOrDetect(e))
                    enemies.push_back(e);

        // 1) Spell Lock: the best enemy cast anywhere near; in reach -> lock, a heal / crowd control out of reach -> run
        uint32 const lock = silenced ? 0 : HighestKnown(pet, {19244, 19647});
        if (lock && !pet->HasSpellCooldown(lock))
        {
            Player* best = nullptr;
            int bestScore = 0;
            bool bestInReach = false;
            for (Player* e : enemies)
            {
                Spell* sp = e->GetCurrentSpell(CURRENT_GENERIC_SPELL);
                if (!sp)
                    sp = e->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
                if (!sp)
                    continue;
                int sc = LockScore(sp);
                if (!sc)
                    continue;
                bool const inReach = pet->IsWithinDistInMap(e, 30.0f) && pet->IsWithinLOSInMap(e);
                if (!inReach && sc < 2)
                    continue;  // only a heal or a crowd control is worth the run
                sc = sc * 2 + (inReach ? 1 : 0);
                if (sc > bestScore)
                {
                    bestScore = sc;
                    best = e;
                    bestInReach = inReach;
                }
            }
            if (best)
            {
                Spell* sp = best->GetCurrentSpell(CURRENT_GENERIC_SPELL);
                if (!sp)
                    sp = best->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
                std::string const what = sp ? sp->GetSpellInfo()->SpellName[0] : "?";
                if (bestInReach)
                {
                    if (PetCast(pet, best, lock))
                    {
                        LOG_INFO("module", "[PetAuto] {}'s felhunter: Spell Lock -> {} ({})", p->GetName(), best->GetName(),
                                 what);
                        return;
                    }
                }
                else
                {
                    Send(pet, best);
                    LOG_INFO("module", "[PetAuto] {}'s felhunter: runs to {} for a Spell Lock ({})", p->GetName(),
                             best->GetName(), what);
                    return;
                }
            }
        }

        // 2) Devour Magic: a magic crowd control off the owner, then a party member; out of reach -> run to them
        uint32 const devour = silenced ? 0 : HighestKnown(pet, {19505, 19731, 19734, 19736, 27276, 27277, 48011});
        if (devour && !pet->HasSpellCooldown(devour))
        {
            std::vector<Player*> mates{p};
            if (Group* g = p->GetGroup())
                for (GroupReference* r = g->GetFirstMember(); r; r = r->next())
                    if (Player* m = r->GetSource())
                        if (m != p && m->IsInWorld() && m->GetMap() == p->GetMap())
                            mates.push_back(m);
            for (Player* m : mates)
            {
                if (!m->IsAlive() || !p->IsWithinDistInMap(m, 60.0f) || !MagicCc(m))
                    continue;
                if (pet->IsWithinDistInMap(m, 30.0f) && pet->IsWithinLOSInMap(m))
                {
                    if (PetCast(pet, m, devour))
                    {
                        LOG_INFO("module", "[PetAuto] {}'s felhunter: Devour Magic -> {}", p->GetName(), m->GetName());
                        return;
                    }
                    continue;
                }
                pet->AttackStop();
                pet->GetMotionMaster()->Clear();
                pet->GetMotionMaster()->MoveFollow(m, 2.0f, 0.0f);
                LOG_INFO("module", "[PetAuto] {}'s felhunter: runs to {} for a Devour Magic", p->GetName(), m->GetName());
                return;
            }
        }

        // 3) Attack: the owner's target; without one, the enemy hitting the owner / the party, else the nearest enemy
        Unit* sel = p->GetSelectedUnit();
        Player* want = (sel && sel->IsPlayer() && Fair(p, sel)) ? sel->ToPlayer() : nullptr;
        if (!want)
        {
            float bestD = 1e9f;
            for (Player* e : enemies)
            {
                if (!Fair(p, e))
                    continue;
                Unit* v = e->GetVictim();
                bool const onUs = v && (v == p || (v->IsPlayer() && p->IsInSameRaidWith(v->ToPlayer())));
                float const d = pet->GetDistance(e) - (onUs ? 100.0f : 0.0f);
                if (d < bestD)
                {
                    bestD = d;
                    want = e;
                }
            }
        }
        if (want && pet->GetVictim() != want)
        {
            Send(pet, want);
            LOG_INFO("module", "[PetAuto] {}'s felhunter: attacks {}", p->GetName(), want->GetName());
        }
    }
}

class BotTacticsPetAutopilot : public PlayerScript
{
public:
    BotTacticsPetAutopilot() : PlayerScript("BotTacticsPetAutopilot", {PLAYERHOOK_ON_UPDATE}) { }

    // (owner 2026-12-02: "after Fel Domination the resummoned pet sometimes does not belong to me - no pet bar, Soul Link
    // fails") for real warlocks / hunters: every new pet is logged with how the server sees it, and its action bar is
    // sent again 0.5 s after it appeared; a pet slot / summon field set without a pet object is logged once
    struct PetWatch
    {
        uint64 lastPet = 0;
        uint32 resendIn = 0;
        uint64 orphan = 0;
    };
    std::unordered_map<uint32, PetWatch> _watch;

    void WatchPet(Player* p, uint32 step)
    {
        PetWatch& w = _watch[p->GetGUID().GetCounter()];
        Pet* pet = p->GetPet();
        if (pet && pet->GetGUID().GetRawValue() != w.lastPet)
        {
            w.lastPet = pet->GetGUID().GetRawValue();
            w.resendIn = 500;
            LOG_INFO("module", "[PetLog] {}: new pet {} (entry {}) | owner ok {} | charm info {} | summon field {}",
                     p->GetName(), pet->GetName(), pet->GetEntry(), pet->GetOwnerGUID() == p->GetGUID(),
                     pet->GetCharmInfo() != nullptr, p->GetMinionGUID() == pet->GetGUID());
        }
        if (!pet)
        {
            w.lastPet = 0;
            ObjectGuid const slot = p->GetPetGUID(), minion = p->GetMinionGUID();
            uint64 const odd = slot ? slot.GetRawValue() : minion.GetRawValue();
            if (odd && odd != w.orphan)
            {
                w.orphan = odd;
                LOG_INFO("module", "[PetLog] {}: pet slot {} / summon field {} set but no pet object", p->GetName(),
                         slot.ToString(), minion.ToString());
            }
        }
        if (w.resendIn)
        {
            w.resendIn = w.resendIn > step ? w.resendIn - step : 0;
            if (!w.resendIn && pet && pet->IsAlive())
            {
                p->PetSpellInitialize();
                LOG_INFO("module", "[PetLog] {}: pet bar sent for {}", p->GetName(), pet->GetName());
            }
        }
    }

    void OnPlayerUpdate(Player* p, uint32 diff) override
    {
        if (!p || !p->GetSession() || (p->getClass() != CLASS_WARLOCK && p->getClass() != CLASS_HUNTER) ||
            GET_PLAYERBOT_AI(p))
            return;
        {
            std::lock_guard<std::mutex> l(g_mx);
            uint32& w = g_wait[p->GetGUID().GetCounter()];
            if (w > diff)
            {
                w -= diff;
                return;
            }
            w = TICK_MS;
            WatchPet(p, TICK_MS);
        }
        if (p->GetPet() && On(p))
            Tick(p);
    }
};

class BotTacticsPetAutopilotCommand : public CommandScript
{
public:
    BotTacticsPetAutopilotCommand() : CommandScript("BotTacticsPetAutopilotCommand") { }

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable table = {{"petauto", HandlePetAuto, SEC_PLAYER, Console::No}};
        return table;
    }

    // .petauto [on|off]: the felhunter autopilot for the player's own pet (saved per character)
    static bool HandlePetAuto(ChatHandler* handler, Optional<std::string> arg)
    {
        Player* p = handler->GetSession() ? handler->GetSession()->GetPlayer() : nullptr;
        if (!p)
            return false;
        bool on = !On(p);
        if (arg)
            on = (*arg == "on" || *arg == "1");
        p->UpdatePlayerSetting(kSetting, 0, on ? 1 : 0);
        handler->PSendSysMessage("Felhunter autopilot {} (Spell Lock on heals / crowd control / long casts, Devour Magic "
                                 "on crowd control on you and your party).", on ? "ON" : "OFF");
        return true;
    }
};

void AddSC_bot_tactics_pet_autopilot()
{
    new BotTacticsPetAutopilot();
    new BotTacticsPetAutopilotCommand();
}
