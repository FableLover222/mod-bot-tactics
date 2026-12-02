/*
 * mod-bot-tactics - PvP brain, implementation (see Brain.h and the layout note in Core.h). Included once, at the
 * end of BotTacticsModule.cpp.
 *
 * Adding a spec (full guide: E:/WoW/build/BRAIN_SPEC_GUIDE.md):
 *   1. a new header brain/Spec<Class><Spec>.h with the rotation hooks and a const MeleeSpec / RangedSpec /
 *      HealerSpec (see SpecWarriorArms.h, SpecHunterMM.h, SpecPriestDisc.h); its Kit (ability table) goes in the
 *      same header or, when shared, in ClassData.h
 *   2. one #include line below (after the Role*.h headers)
 *   3. one SPECS[] row: {CLASS_x, talentTab, Role::y, stage, ranged, healer, melee} (stage 2 = needs
 *      BotTactics.Brain.Melee / bench override 2)
 * Steps 2 and 3 touch this file: send them to the coordinator (core owner integrates them).
 */

#include "brain/Core.h"

#include "CellImpl.h"
#include "GridNotifiers.h"
#include "GridNotifiersImpl.h"
#include "Group.h"

#include <unordered_set>
#include "brain/ClassData.h"
#include "brain/MindGames.h"
#include "brain/RoleRanged.h"
#include "brain/RoleHealer.h"
#include "brain/RoleMelee.h"
#include "brain/Professions.h"
#include "brain/Cohesion.h"
#include "brain/SpecHunterMM.h"
#include "brain/SpecPriestDisc.h"
#include "brain/SpecWarriorArms.h"
#include "brain/SpecDkUnholy.h"
#include "brain/SpecPaladinRet.h"
#include "brain/SpecRogue.h"
#include "brain/SpecDruidFeral.h"
#include "brain/SpecShamanEnh.h"
#include "brain/SpecWarriorFury.h"
#include "brain/SpecDkFrost.h"
#include "brain/SpecDkBlood.h"
#include "brain/SpecMageFrost.h"
#include "brain/SpecMageFire.h"
#include "brain/SpecMageArcane.h"
#include "brain/SpecWarlockAffliction.h"
#include "brain/SpecDruidBalance.h"
#include "brain/SpecPriestShadow.h"
#include "brain/SpecPriestHoly.h"
#include "brain/SpecWarlockDestruction.h"
#include "brain/SpecShamanEle.h"
#include "brain/SpecShamanResto.h"
#include "brain/SpecDruidResto.h"
#include "brain/SpecPaladinHoly.h"
#include "brain/SpecWarriorProt.h"
#include "brain/SpecWarlockDemonology.h"
#include "brain/SpecHunterBM.h"
#include "brain/SpecHunterSurv.h"
#include "brain/Prebuff.h"
#include "brain/PrebuffTeam.h"
#include "brain/Team.h"
#include "brain/Control.h"
#include "brain/FeralCtl.h"
#include "brain/AntiRestealth.h"
#include "brain/Racial.h"
#include "brain/TeamChain.h"
#include "brain/Calls.h"

namespace BrainImpl
{
    // ------------------------------------------------------------------------------------------------
    // spec registry: class + talent tab -> role executor. stage 2 = melee specs (override 2 / Brain.Melee).
    // ------------------------------------------------------------------------------------------------
    enum class Role : uint8
    {
        Ranged,
        Healer,
        Melee
    };

    struct SpecDef
    {
        uint8 cls;
        uint8 tab;
        Role role;
        uint8 stage;
        RangedSpec const* ranged;
        HealerSpec const* healer;
        MeleeSpec const* melee;
    };

    SpecDef const SPECS[] = {
        {CLASS_HUNTER, 1, Role::Ranged, 1, &SPEC_HUNTER_MM, nullptr, nullptr},
        {CLASS_PRIEST, 0, Role::Healer, 1, nullptr, &SPEC_PRIEST_DISC, nullptr},
        {CLASS_WARRIOR, 0, Role::Melee, 2, nullptr, nullptr, &SPEC_WARRIOR_ARMS},
        {CLASS_DEATH_KNIGHT, 2, Role::Melee, 2, nullptr, nullptr, &SPEC_DK_UNHOLY},
        {CLASS_PALADIN, 2, Role::Melee, 2, nullptr, nullptr, &SPEC_PALADIN_RET},
        {CLASS_ROGUE, 2, Role::Melee, 2, nullptr, nullptr, &SPEC_ROGUE_SUB},
        {CLASS_DRUID, 1, Role::Melee, 2, nullptr, nullptr, &SPEC_DRUID_FERAL},
        {CLASS_SHAMAN, 1, Role::Melee, 2, nullptr, nullptr, &SPEC_SHAMAN_ENH},
        {CLASS_WARRIOR, 1, Role::Melee, 2, nullptr, nullptr, &SPEC_WARRIOR_FURY},
        {CLASS_DEATH_KNIGHT, 1, Role::Melee, 2, nullptr, nullptr, &SPEC_DK_FROST},
        {CLASS_ROGUE, 0, Role::Melee, 2, nullptr, nullptr, &SPEC_ROGUE_ASSA},
        {CLASS_DEATH_KNIGHT, 0, Role::Melee, 2, nullptr, nullptr, &SPEC_DK_BLOOD},
        {CLASS_ROGUE, 1, Role::Melee, 2, nullptr, nullptr, &SPEC_ROGUE_COMBAT},
        {CLASS_MAGE, 1, Role::Ranged, 1, &SPEC_MAGE_FIRE, nullptr, nullptr},
        {CLASS_MAGE, 0, Role::Ranged, 1, &SPEC_MAGE_ARCANE, nullptr, nullptr},
        {CLASS_MAGE, 2, Role::Ranged, 1, &SPEC_MAGE_FROST, nullptr, nullptr},
        {CLASS_WARLOCK, 0, Role::Ranged, 1, &SPEC_WARLOCK_AFF, nullptr, nullptr},
        {CLASS_DRUID, 0, Role::Ranged, 1, &SPEC_DRUID_BALANCE, nullptr, nullptr},
        {CLASS_PRIEST, 2, Role::Ranged, 1, &SPEC_PRIEST_SHADOW, nullptr, nullptr},
        {CLASS_WARLOCK, 2, Role::Ranged, 1, &SPEC_WARLOCK_DESTRO, nullptr, nullptr},
        {CLASS_SHAMAN, 0, Role::Ranged, 1, &SPEC_SHAMAN_ELE, nullptr, nullptr},
        {CLASS_SHAMAN, 2, Role::Healer, 1, nullptr, &SPEC_SHAMAN_RESTO, nullptr},  // staged: FindSpecFor (shaman.resto_brain)
        {CLASS_DRUID, 2, Role::Healer, 1, nullptr, &SPEC_DRUID_RESTO, nullptr},
        {CLASS_PALADIN, 0, Role::Healer, 1, nullptr, &SPEC_PALADIN_HOLY, nullptr},
        {CLASS_PRIEST, 1, Role::Healer, 1, nullptr, &SPEC_PRIEST_HOLY, nullptr},
        {CLASS_WARRIOR, 2, Role::Melee, 2, nullptr, nullptr, &SPEC_WARRIOR_PROT},
        {CLASS_WARLOCK, 1, Role::Ranged, 1, &SPEC_WARLOCK_DEMO, nullptr, nullptr},
        {CLASS_HUNTER, 0, Role::Ranged, 1, &SPEC_HUNTER_BM, nullptr, nullptr},
        {CLASS_HUNTER, 2, Role::Ranged, 1, &SPEC_HUNTER_SURV, nullptr, nullptr},
    };

    SpecDef const* FindSpec(uint8 cls, uint8 tab)
    {
        for (SpecDef const& d : SPECS)
            if (d.cls == cls && d.tab == tab)
                return &d;
        return nullptr;
    }

    // The spec row of this bot. Restoration shaman is staged behind shaman.resto_brain (default 0; per spec in
    // BotTactics.Brain.Params "shaman:2/shaman.resto_brain=1", on the bench pA= / pB=): while it is off the bot has
    // no row, so it plays the playerbots AI exactly as before the row existed.
    SpecDef const* FindSpecFor(Player* bot, uint8 cls, uint8 tab)
    {
        SpecDef const* d = FindSpec(cls, tab);
        if (d && d->healer == &SPEC_SHAMAN_RESTO &&
            PrmRow(bot->GetGUID().GetRawValue(), cls, tab)[PRM_SHAMAN_RESTO_BRAIN].load(std::memory_order_relaxed) < 0.5f)
            return nullptr;
        return d;
    }

    // Brain on for this bot and this spec stage? ov: bench override (-1 = follow config, 0 = off, 1 = stage 1
    // specs, 2 = all specs).
    bool StageOn(SpecDef const* d, int ov)
    {
        if (!d || ov == 0)
            return false;
        if (ov < 0)
            return g_enabled.load(std::memory_order_relaxed) &&
                   (d->stage < 2 || g_meleeEnabled.load(std::memory_order_relaxed));
        return d->stage < 2 || ov >= 2;
    }

    bool BrainDriven(Player* p)
    {
        PlayerbotAI* ai = GET_PLAYERBOT_AI(p);
        if (!ai || ai->IsLegacyPvp())
            return false;
        SpecDef const* d = FindSpecFor(p, p->getClass(), AiFactory::GetPlayerSpecTab(p));
        return StageOn(d, OverrideOf(p->GetGUID().GetRawValue()));
    }

    // ------------------------------------------------------------------------------------------------
    // entry
    // ------------------------------------------------------------------------------------------------
    // ------------------------------------------------------------------------------------------------
    // contexts outside arenas (duel / world PvP / battleground): the brain drives a bot only while it is itself in
    // a fight with an enemy player; anything else (PvE, questing, following a master) stays with playerbots.
    // ------------------------------------------------------------------------------------------------
    enum class Where : uint8
    {
        Arena,
        Bg,
        Duel,
        World
    };

    std::atomic<bool> g_duelOn{false}, g_worldOn{false}, g_bgOn{false};
    // bots the brain drove outside arenas at their last tick (to hand them back cleanly)
    std::mutex g_actLock;
    std::unordered_set<uint64> g_active;
    std::atomic<uint32> g_activeCount{0};
    constexpr float WORLD_RANGE = 40.0f;

    bool OwnedByPlayer(Unit* u, Player*& owner)
    {
        owner = nullptr;
        if (!u)
            return false;
        if (Player* p = u->ToPlayer())
            owner = p;
        else if (Unit* o = u->GetCharmerOrOwner())
            owner = o->ToPlayer();
        return owner != nullptr;
    }

    // An enemy player in a fight with `u`: its victim, or one of its attackers (a pet counts for its owner).
    bool PlayerFightOf(Player* bot, Unit* u)
    {
        Player* o = nullptr;
        if (OwnedByPlayer(u->GetVictim(), o) && o != bot && bot->IsValidAttackTarget(o))
            return true;
        for (Unit* a : u->getAttackers())
            if (OwnedByPlayer(a, o) && o != bot && bot->IsValidAttackTarget(o))
                return true;
        return false;
    }

    // Hand the bot back to playerbots: restore the pet's reaction, drop our movement so its follow / combat movement
    // takes over at once.
    void Release(Player* bot)
    {
        BotState& s = StateOf(bot);
        if (s.petPassive)
            if (Pet* pet = bot->GetPet())
                if (pet->IsAlive() && pet->GetReactState() == REACT_PASSIVE)
                    pet->SetReactState(REACT_DEFENSIVE);
        s.petPassive = false;
        if (s.moving)
        {
            bot->GetMotionMaster()->Clear();
            bot->StopMoving();
        }
        s.moving = false;
        s.swapTo.Clear();
        s.st = St::None;
    }

    // activations outside arenas by Where (bench / live check: "[Brain] outside arenas" line every 60 s with activity)
    std::atomic<uint32> g_actCount[4] = {};
    std::atomic<uint32> g_lastSummaryMs{0};

    void Summary(uint32 now)
    {
        uint32 last = g_lastSummaryMs.load(std::memory_order_relaxed);
        if (now - last < 60000 || !g_lastSummaryMs.compare_exchange_strong(last, now))
            return;
        {
            // bots that logged out while driven: drop them (else every bot keeps taking the release path)
            std::lock_guard<std::mutex> lock(g_actLock);
            for (auto it = g_active.begin(); it != g_active.end();)
                it = ObjectAccessor::FindConnectedPlayer(ObjectGuid(*it)) ? std::next(it) : g_active.erase(it);
            g_activeCount.store(uint32(g_active.size()), std::memory_order_relaxed);
        }
        uint32 d = g_actCount[uint8(Where::Duel)].exchange(0), w = g_actCount[uint8(Where::World)].exchange(0),
               b = g_actCount[uint8(Where::Bg)].exchange(0);
        if (d || w || b || g_activeCount.load())
            LOG_INFO("module", "[Brain] outside arenas: active now {}, fights started in the last 60 s: duel {} world {} bg {}",
                     g_activeCount.load(), d, w, b);
    }

    void MarkActive(Player* bot, bool on, Where where = Where::World)
    {
        uint64 raw = bot->GetGUID().GetRawValue();
        bool was;
        {
            std::lock_guard<std::mutex> lock(g_actLock);
            was = g_active.count(raw) != 0;
            if (on && !was)
                g_active.insert(raw);
            else if (!on && was)
                g_active.erase(raw);
            g_activeCount.store(uint32(g_active.size()), std::memory_order_relaxed);
        }
        if (was && !on)
            Release(bot);
        if (on && !was)
            g_actCount[uint8(where)].fetch_add(1, std::memory_order_relaxed);
        Summary(getMSTime());
    }

    // returns false (and hands the bot back if we drove it) - the common exit outside arenas
    bool Off(Player* bot)
    {
        if (g_activeCount.load(std::memory_order_relaxed))
        {
            MarkActive(bot, false);
            Summary(getMSTime());
        }
        return false;
    }

    // ------------------------------------------------------------------------------------------------
    // the master's commands (owner report 2026-11-17: "attack" on his target was ignored while the brain drove the
    // bots). Playerbots chat commands reach us through PlayerbotAI::chatCommandHook as the engine handles them; the
    // hook below hands the bot back for a moment while commands wait, so stay / flee / follow / passive run as always.
    // ------------------------------------------------------------------------------------------------
    std::atomic<bool> g_obey{true};          // BotTactics.Brain.ObeyMaster
    constexpr uint32 ORDER_MAX_MS = 120000;  // an order holds at most this long
    constexpr uint32 ORDER_BAD_MS = 15000;   // ... and is dropped after this long out of reach / immune / unattackable
    constexpr uint32 FOLLOW_FREE_MS = 5000;  // "follow": playerbots moves the bot to its master meanwhile

    int8 RtiIndex(std::string const& rti)
    {
        static char const* const NAMES[] = {"star", "circle", "diamond", "triangle", "moon", "square", "cross", "skull"};
        for (int8 i = 0; i < 8; ++i)
            if (rti == NAMES[i])
                return i;
        return -1;
    }

    // From the bot's master or a real player of its group (the security check of playerbots already ran).
    bool FromCommander(Player* bot, PlayerbotAI* ai, Player* from)
    {
        if (!from || from == bot)
            return false;
        if (from == ai->GetMaster())
            return true;
        return !GET_PLAYERBOT_AI(from) && bot->GetGroup() && from->GetGroup() == bot->GetGroup();
    }

    void SetOrder(Order& o, ObjectGuid tgt, bool fromRti, uint32 now)
    {
        o.tgt = tgt;
        o.ms = now;
        o.badSince = 0;
        o.fromRti = fromRti;
        o.freeUntil = 0;
    }

    // PlayerbotAI::chatCommandHook: the bot's map thread, as playerbots handles the command.
    void OnChatCommand(Player* bot, Player* from, std::string const& cmd)
    {
        if (!g_obey.load(std::memory_order_relaxed))
            return;
        PlayerbotAI* ai = bot ? GET_PLAYERBOT_AI(bot) : nullptr;
        if (!ai || !FromCommander(bot, ai, from))
            return;
        uint32 now = getMSTime();
        bool attack = cmd == "attack" || cmd == "pull" || cmd == "pull back" ||
                      (cmd == "tank attack" && PlayerbotAI::IsTank(bot));
        bool attackRti = cmd == "pull rti" || cmd == "attack rti target";
        bool cancel = cmd == "follow" || cmd == "stay" || cmd == "flee" || cmd == "runaway" || cmd == "warning" ||
                      cmd == "move from group" || cmd == "grind" || cmd == "reset" || cmd == "reset botAI" ||
                      cmd.find("passive") != std::string::npos;
        // owner team calls (Calls.h): "cc" = CC the enemy healer now, "peel" = CC the enemy on our healer now
        if (cmd == "cc" || cmd == "peel")
        {
            Order& oc = OrderOf(bot);
            (cmd == "cc" ? oc.callCc : oc.callPeel) = now | 1;
            LOG_DEBUG("module", "[Brain] {} call '{}' from {}", bot->GetName(), cmd, from->GetName());
            return;
        }
        if (!attack && !attackRti && !cancel)
            return;
        Order& o = OrderOf(bot);
        if (attack)
        {
            // an enemy player (not a pet / mob: the brain targets players) - anything else replaces the old order
            ObjectGuid t = from->GetTarget();
            if (t && t.IsPlayer())
                SetOrder(o, t, false, now);
            else
                o.tgt.Clear();
        }
        else if (attackRti)
        {
            Group* g = bot->GetGroup();
            int8 idx = RtiIndex(ai->GetAiObjectContext()->GetValue<std::string>("rti")->Get());
            ObjectGuid t = g && idx >= 0 ? g->GetTargetIcon(uint8(idx)) : ObjectGuid::Empty;
            if (t && t.IsPlayer())
                SetOrder(o, t, true, now);
            else
                o.tgt.Clear();
        }
        else
        {
            o.tgt.Clear();
            o.freeUntil = cmd == "follow" ? (now + FOLLOW_FREE_MS) | 1 : 0;
        }
        LOG_DEBUG("module", "[Brain] {} command '{}' from {}: order {}", bot->GetName(), cmd, from->GetName(),
                  o.tgt ? o.tgt.ToString() : "none");
    }

    // Commands that keep the bot out of the fight or in place (flee = passive, "stay", "runaway", "move from
    // group"): playerbots plays them as without the brain. Only for bots of a real player.
    bool MasterHolds(Player* bot, PlayerbotAI* ai)
    {
        Player* m = ai->GetMaster();
        if (!m || m == bot || GET_PLAYERBOT_AI(m))
            return false;
        return ai->HasStrategy("passive", BOT_STATE_COMBAT) || ai->HasStrategy("stay", BOT_STATE_COMBAT) ||
               ai->HasStrategy("runaway", BOT_STATE_COMBAT) || ai->HasStrategy("move from group", BOT_STATE_COMBAT);
    }

    // The ordered target now: the raid-target icon when it changed (a new mark = a new command), else the last
    // order. Dead / gone = dropped; out of reach, immune or unattackable for ORDER_BAD_MS = dropped; meanwhile nullptr.
    Player* OrderTarget(Player* bot, PlayerbotAI* ai, Order& o, uint32 now)
    {
        Group* g = bot->GetGroup();
        int8 idx = g ? RtiIndex(ai->GetAiObjectContext()->GetValue<std::string>("rti")->Get()) : -1;
        ObjectGuid icon = idx >= 0 ? g->GetTargetIcon(uint8(idx)) : ObjectGuid::Empty;
        if (icon != o.rtiSeen)
        {
            o.rtiSeen = icon;
            if (icon && icon.IsPlayer())
                SetOrder(o, icon, true, now);
            else if (o.fromRti)
                o.tgt.Clear();
        }
        if (!o.tgt)
            return nullptr;
        Player* t = ObjectAccessor::GetPlayer(*bot, o.tgt);
        if (!t || !t->IsAlive() || now - o.ms > ORDER_MAX_MS)
        {
            o.tgt.Clear();
            return nullptr;
        }
        if (bot->IsValidAttackTarget(t) && bot->IsWithinDistInMap(t, WORLD_RANGE) && !DamageImmune(t))
        {
            o.badSince = 0;
            return t;
        }
        if (!o.badSince)
            o.badSince = now;
        else if (now - o.badSince > ORDER_BAD_MS)
            o.tgt.Clear();
        return nullptr;
    }

    bool HookInner(Player* bot, PlayerbotAI* ai, uint32 elapsed);

    bool Hook(Player* bot, PlayerbotAI* ai, uint32 elapsed)
    {
        if (HookInner(bot, ai, elapsed))
            return true;
        return CohesionOld(bot, ai, elapsed);
    }

    bool HookInner(Player* bot, PlayerbotAI* ai, uint32 elapsed)
    {
        Battleground* bg = bot->GetBattleground();
        Where where = Where::Arena;
        if (bg && bg->isArena())
        {
            if (bg->GetStatus() != STATUS_IN_PROGRESS)
            {
                // arena preparation: the enemy team is known - warlock pet by matchup (the AI engine keeps running)
                if (bg->GetStatus() == STATUS_WAIT_JOIN && bot->getClass() == CLASS_WARLOCK &&
                    (g_enabled.load(std::memory_order_relaxed) || g_anyOverride.load(std::memory_order_relaxed)))
                {
                    std::vector<Player*> opp;
                    for (auto const& kv : bg->GetPlayers())
                        if (kv.second && kv.second->GetBgTeamId() != bot->GetBgTeamId())
                            opp.push_back(kv.second);
                    LockMatchupPet(bot, opp, false);
                    LockPrepPetTop(bot);
                }
                // arena preparation: buff the whole team (PrebuffTeam.h)
                if (bg->GetStatus() == STATUS_WAIT_JOIN && PrebuffTeam(bot, ai, bg))
                    return true;
                return false;
            }
        }
        else
        {
            // battleground preparation: buff the group (PrebuffTeam.h)
            if (bg && bg->GetStatus() == STATUS_WAIT_JOIN && PrebuffTeam(bot, ai, bg))
                return true;
            // druid.forms bit 1: back into the form before the fight (out of combat the brain is off in a BG)
            if (bg && bot->getClass() == CLASS_DRUID && bg->GetStatus() == STATUS_IN_PROGRESS && DruidBgForm(bot, bg))
                return true;
            // cheap exits first: this runs for every bot on every AI update
            if (!g_duelOn.load(std::memory_order_relaxed) && !g_worldOn.load(std::memory_order_relaxed) &&
                !g_bgOn.load(std::memory_order_relaxed) && !g_anyOverride.load(std::memory_order_relaxed))
                return g_activeCount.load(std::memory_order_relaxed) ? Off(bot) : false;
            bool duel = bot->duel && bot->duel->State == DUEL_STATE_IN_PROGRESS && bot->duel->Opponent;
            // a duel before it starts (challenged / countdown): the opponent is known - warlock pet by matchup
            if (!duel && bot->duel && bot->duel->Opponent && bot->getClass() == CLASS_WARLOCK && !bot->IsInCombat())
                LockMatchupPet(bot, {bot->duel->Opponent}, false);
            // the duel countdown: self buffs, absorbs, forms, totems before the first hit (owner feedback 2026-11-14)
            if (!duel && bot->duel && bot->duel->Opponent && bot->duel->State == DUEL_STATE_COUNTDOWN && !bot->IsInCombat() &&
                bot->IsAlive())
            {
                int ovp = g_anyOverride.load(std::memory_order_relaxed) ? OverrideOf(bot->GetGUID().GetRawValue()) : -1;
                SpecDef const* d0 = FindSpecFor(bot, bot->getClass(), AiFactory::GetPlayerSpecTab(bot));
                if (d0 && (ovp > 0 || (ovp < 0 && g_duelOn.load(std::memory_order_relaxed))) && !ai->IsLegacyPvp() &&
                    (d0->stage < 2 || ovp >= 2 || (ovp < 0 && g_meleeEnabled.load(std::memory_order_relaxed))))
                {
                    Ctx pc;
                    pc.bot = bot;
                    pc.ai = ai;
                    pc.s = &StateOf(bot);
                    pc.now = getMSTime();
                    pc.world = true;
                    Prebuff(pc, bot->duel->Opponent);
                }
            }
            // rogue-priest TEMP arm (disc.team bit 524288): a Disc out of combat in the world with an attackable enemy
            // player within 30 yd shields itself before the opener lands (Inner Fire, PW:Shield, Fear Ward vs a
            // warrior - Prebuff.h); owner, live13: rogues opened on unshielded priests
            if (!duel && !bot->IsInCombat() && !bg && bot->getClass() == CLASS_PRIEST && bot->IsAlive() && !bot->IsMounted() &&
                g_worldOn.load(std::memory_order_relaxed) && AiFactory::GetPlayerSpecTab(bot) == 0 &&
                (uint32(PrmRow(bot->GetGUID().GetRawValue(), bot->getClass(), 0)[PRM_DISC_TEAM].load(std::memory_order_relaxed)) & 524288u))
            {
                Player* threat = nullptr;
                for (ObjectGuid const& g : ai->GetAiObjectContext()->GetValue<GuidVector>("nearest enemy players")->Get())
                    if (Player* e = ObjectAccessor::GetPlayer(*bot, g))
                        if (e->IsAlive() && bot->IsValidAttackTarget(e) && bot->IsWithinDistInMap(e, 30.0f) &&
                            (!threat || bot->GetDistance(e) < bot->GetDistance(threat)))
                            threat = e;
                if (threat)
                {
                    Ctx pc;
                    pc.bot = bot;
                    pc.ai = ai;
                    pc.s = &StateOf(bot);
                    pc.now = getMSTime();
                    pc.world = true;
                    pc.pv = PrmRow(bot->GetGUID().GetRawValue(), bot->getClass(), 0);
                    Prebuff(pc, threat);
                }
            }
            if (!duel && !bot->IsInCombat())
                return Off(bot);
            if (duel)
                where = Where::Duel;
            else if (bg)
            {
                if (bg->GetStatus() != STATUS_IN_PROGRESS)
                    return Off(bot);
                where = Where::Bg;
            }
            else
            {
                Map* m = bot->GetMap();
                if (!m || m->Instanceable())  // dungeons / raids: PvE only
                    return Off(bot);
                where = Where::World;
            }
        }
        if (!bot->IsAlive() || bot->HasAura(27827))
            return where == Where::Arena ? false : Off(bot);
        uint64 raw = bot->GetGUID().GetRawValue();
        int ov = g_anyOverride.load(std::memory_order_relaxed) ? OverrideOf(raw) : -1;
        bool on;
        switch (where)
        {
            case Where::Arena: on = ov > 0 || (ov < 0 && g_enabled.load(std::memory_order_relaxed)); break;
            case Where::Duel: on = ov > 0 || (ov < 0 && g_duelOn.load(std::memory_order_relaxed)); break;
            case Where::Bg: on = ov > 0 || (ov < 0 && g_bgOn.load(std::memory_order_relaxed)); break;
            default: on = ov > 0 || (ov < 0 && g_worldOn.load(std::memory_order_relaxed)); break;
        }
        if (!on || ai->IsLegacyPvp())
            return where == Where::Arena ? false : Off(bot);
        // the master's commands (in a group - a master's bots always are; not in a duel: one opponent, no orders)
        Player* ordered = nullptr;
        uint32 callCc = 0, callPeel = 0;
        if (where != Where::Duel && bot->GetGroup() && g_obey.load(std::memory_order_relaxed))
        {
            uint32 t0 = getMSTime();
            Order& o = OrderOf(bot);
            callCc = o.callCc;
            callPeel = o.callPeel;
            // chat commands waiting: hand the bot back so the engine runs them now (chatCommandHook records them);
            // at most 1.5 s in a row (an engine that cannot take them yet must not switch the brain off)
            if (ai->HasDueChatCommands())
            {
                if (!o.pendSince)
                    o.pendSince = t0 | 1;
                if (t0 - o.pendSince < 1500)
                    return where == Where::Arena ? false : Off(bot);
            }
            else
                o.pendSince = 0;
            if (where != Where::Arena)
            {
                // "follow": playerbots brings the bot to its master first; flee / stay / runaway / passive: as ordered
                if (o.freeUntil && int32(o.freeUntil - t0) > 0)
                    return Off(bot);
                o.freeUntil = 0;
                if (MasterHolds(bot, ai))
                    return Off(bot);
            }
            ordered = OrderTarget(bot, ai, o, t0);
        }
        // outside arenas the spec must be ours (stage 2 = melee needs Brain.Melee or bench override 2)
        auto specOk = [&]() {
            SpecDef const* d0 = FindSpecFor(bot, bot->getClass(), AiFactory::GetPlayerSpecTab(bot));
            return d0 && (d0->stage < 2 || ov >= 2 || (ov < 0 && g_meleeEnabled.load(std::memory_order_relaxed)));
        };
        if (where == Where::Duel && !specOk())
            return Off(bot);

        // allies / enemies by context ---------------------------------------------------------------
        std::vector<Player*> allies, enemies, unseen;
        TeamId team = bot->GetBgTeamId();
        uint64 coachKey = 0;
        GameObject* duelFlag = nullptr;
        if (where == Where::Arena)
        {
            coachKey = (uint64(bg->GetInstanceID()) << 1) | uint64(team == TEAM_HORDE ? 1 : 0);
            for (auto const& kv : bg->GetPlayers())
            {
                Player* p = kv.second;
                if (!p || !p->IsInWorld() || p->GetMap() != bot->GetMap() || !p->IsAlive() || p->HasAura(27827))
                    continue;
                if (p->GetBgTeamId() == team)
                    allies.push_back(p);
                else if (bot->CanSeeOrDetect(p))
                    enemies.push_back(p);
                else
                    unseen.push_back(p);
            }
        }
        else if (where == Where::Duel)
        {
            Player* op = bot->duel->Opponent;
            if (!op->IsInWorld() || op->GetMap() != bot->GetMap() || !op->IsAlive())
                return Off(bot);
            allies.push_back(bot);
            bool sees = bot->CanSeeOrDetect(op);
            // core.stealth_blind (bench handicap, default 0): a stealthed opponent is never detected, so it always gets
            // its opener - a bot rogue walks up frontally and was detected at ~5 yd (Frost Nova before every Cheap Shot)
            if (sees && op->HasStealthAura() && !op->HasAura(1543) /* Flare */ &&
                PrmRow(raw, bot->getClass(), AiFactory::GetPlayerSpecTab(bot))[PRM_CORE_STEALTH_BLIND].load(std::memory_order_relaxed) >= 0.5f)
                sees = false;
            (sees ? enemies : unseen).push_back(op);
            coachKey = (uint64(3) << 62) | bot->GetGUID().GetCounter();
            duelFlag = bot->GetMap()->GetGameObject(bot->GetGuidValue(PLAYER_DUEL_ARBITER));
        }
        else
        {
            // engaged = this bot itself fights an enemy player (its victim / an attacker), or - a healer - a
            // group member next to it does; mobs never count
            Group* grp = bot->GetGroup();
            allies.push_back(bot);
            if (where == Where::Bg)
            {
                for (auto const& kv : bg->GetPlayers())
                {
                    Player* p = kv.second;
                    if (p && p != bot && p->IsInWorld() && p->GetMap() == bot->GetMap() && p->IsAlive() &&
                        p->GetBgTeamId() == team && bot->IsWithinDistInMap(p, WORLD_RANGE))
                        allies.push_back(p);
                }
            }
            else if (grp)
            {
                for (GroupReference* ref = grp->GetFirstMember(); ref; ref = ref->next())
                {
                    Player* p = ref->GetSource();
                    if (p && p != bot && p->IsInWorld() && p->GetMap() == bot->GetMap() && p->IsAlive() && !p->duel &&
                        bot->IsWithinDistInMap(p, WORLD_RANGE))
                        allies.push_back(p);
                }
            }
            bool engaged = PlayerFightOf(bot, bot);
            // v111 opener: the playerbots engine already chose an enemy player as its target (its engage decision -
            // world PvP odds, assist, bench) and it is in reach: the brain opens the fight itself (mounted approach,
            // dismount, Charge / ranged opener) instead of waiting for the first hit (v110 world warrior mirror 13-19:
            // the old warrior charged first, the brain Charged 0.28 per fight vs 0.62)
            Player* intent = nullptr;
            // the master's ordered target (in reach): the brain takes the fight to it, fighting us or not (an enemy
            // healer standing back is in no victim / attacker relation with us)
            if (ordered)
                engaged = true;
            if (!engaged)
            {
                Player* o = nullptr;
                Unit* ct = ai->GetAiObjectContext()->GetValue<Unit*>("current target")->Get();
                if (ct && OwnedByPlayer(ct, o) && o && o != bot && o->IsAlive() && bot->IsValidAttackTarget(o) &&
                    bot->IsWithinDistInMap(o, 40.0f) && bot->IsWithinLOSInMap(o))
                {
                    intent = o;
                    engaged = true;
                }
                // v112: or a mutual selection - we have an enemy player selected that has us selected, within 30 yd (v111:
                // the engine sets its current target only after mounting up, the old warrior Charged first anyway)
                else if (Player* sel = ObjectAccessor::GetPlayer(*bot, bot->GetTarget()))
                    if (sel != bot && sel->IsAlive() && sel->GetTarget() == bot->GetGUID() && bot->IsValidAttackTarget(sel) &&
                        bot->IsWithinDistInMap(sel, 30.0f) && bot->IsWithinLOSInMap(sel))
                    {
                        intent = sel;
                        engaged = true;
                    }
            }
            if (!engaged && allies.size() > 1 && IsHealerP(bot))
                for (Player* a : allies)
                    if (a != bot && PlayerFightOf(bot, a))
                    {
                        engaged = true;
                        break;
                    }
            // PvE combat ends here (cheap: victim / attacker sets); the talent-tab lookup only after it
            if (!engaged || !specOk())
                return Off(bot);
            // enemy players in reach that fight one of us (victim / attacker relation, pets for their owners)
            std::vector<Player*> nearby;
            Acore::AnyPlayerInObjectRangeCheck check(bot, WORLD_RANGE, true);
            Acore::PlayerListSearcher<Acore::AnyPlayerInObjectRangeCheck> searcher(bot, nearby, check);
            Cell::VisitObjects(bot, searcher, WORLD_RANGE);
            // BG R1 (bg.focus): an enemy flag carrier / capper in reach is part of the fight although it fights nobody
            bool bgFocus = where == Where::Bg && BgFocusOn(bot, PrmRow(raw, bot->getClass(), AiFactory::GetPlayerSpecTab(bot)));
            for (Player* p : nearby)
            {
                if (p == bot || p->HasAura(27827) || !bot->IsValidAttackTarget(p) ||
                    std::find(allies.begin(), allies.end(), p) != allies.end())
                    continue;
                bool fights = p == intent || p == ordered || (bgFocus && (BgCarriesFlag(p) || BgCapping(p)));
                Player* o = nullptr;
                for (Player* a : allies)
                {
                    if ((OwnedByPlayer(a->GetVictim(), o) && o == p) || (OwnedByPlayer(p->GetVictim(), o) && o == a))
                        fights = true;
                    else
                        for (Unit* at : a->getAttackers())
                            if (OwnedByPlayer(at, o) && o == p)
                                fights = true;
                    if (fights)
                        break;
                }
                if (!fights)
                    continue;
                (bot->CanSeeOrDetect(p) ? enemies : unseen).push_back(p);
            }
            if (enemies.empty() && unseen.empty())
                return Off(bot);
            uint64 who = grp ? grp->GetGUID().GetCounter() : bot->GetGUID().GetCounter();
            coachKey = (uint64(where == Where::Bg ? 2 : 1) << 62) | (uint64(bot->GetMap()->GetInstanceId() & 0xFFFFF) << 40) |
                       (uint64(team == TEAM_HORDE ? 1 : 0) << 39) | (who & 0x7FFFFFFFFFull) | (grp ? 0 : (uint64(1) << 38));
        }

        BotState& s = StateOf(bot);
        uint32 nowMs = getMSTime();
        // a new fight (arena match, or > 5 s since our last tick outside arenas) starts with a fresh state
        uint32 inst = where == Where::Arena ? bg->GetInstanceID() : 0;
        if (s.instance != inst || s.where != uint8(where) || s.coachKey != coachKey ||
            (where != Where::Arena && nowMs - s.lastTickMs > 5000))
        {
            uint8 cls = bot->getClass();
            s = BotState();
            s.instance = inst;
            s.where = uint8(where);
            s.coachKey = coachKey;
            s.cls = cls;
            s.tab = AiFactory::GetPlayerSpecTab(bot);
            s.accum = TICK_MS;
        }
        SpecDef const* def = FindSpecFor(bot, s.cls, s.tab);
        // Resto druid: duel / arena only - in the open world it lost to the old AI (world 1040: warrior 0-32 vs 4-28, hunter 4-28 vs 16-16)
        if (where == Where::World && def && def->healer == &SPEC_DRUID_RESTO)
            return Off(bot);
        if (where == Where::Arena ? !StageOn(def, ov) : !def)
            return where == Where::Arena ? false : Off(bot);
        if (where != Where::Arena)
            MarkActive(bot, true, where);
        s.lastTickMs = nowMs;
        s.accum += elapsed;
        if (s.accum < TICK_MS)
            return true;
        s.accum = 0;
        g_activeTicks.fetch_add(1, std::memory_order_relaxed);

        Ctx c;
        c.bot = bot;
        c.ai = ai;
        c.bg = bg;
        c.s = &s;
        c.now = nowMs;
        c.pv = PrmRow(bot->GetGUID().GetRawValue(), s.cls, s.tab);
        c.world = where != Where::Arena;
        if (duelFlag)
        {
            c.bounded = true;
            c.bx = duelFlag->GetPositionX();
            c.by = duelFlag->GetPositionY();
        }
        c.co = &CoachByKey(coachKey);
        for (Player* p : allies)
        {
            c.allies.push_back(p);
            if (p != bot && !c.partner)
                c.partner = p;
            if (IsHealerP(p))
                c.healer = p;
        }
        for (Player* p : enemies)
        {
            c.enemies.push_back(p);
            Coach::Seen& sn = c.co->seen[p->GetGUID().GetRawValue()];
            sn.x = p->GetPositionX();
            sn.y = p->GetPositionY();
            sn.z = p->GetPositionZ();
            sn.ms = c.now;
        }
        if (ordered && std::find(c.enemies.begin(), c.enemies.end(), ordered) != c.enemies.end())
            c.order = ordered;
        c.callCc = callCc;
        c.callPeel = callPeel;
        for (Player* p : unseen)
        {
            auto it = c.co->seen.find(p->GetGUID().GetRawValue());
            if (it != c.co->seen.end())
                c.hidden.push_back({p, it->second.x, it->second.y, it->second.z, c.now - it->second.ms});
        }

        UpdateCoach(c);
        ControlPets(c);
        MindGamesTick(c);  // mg.mode (MindGames.h): fake casts, enemy fake counter; no-op at 0

        if (Controlled(bot))
        {
            SetState(c, St::Controlled);
            // hotfix 2026-11-18 (owner): a Sap is waited out - no trinket, no Blink, no Berserker Rage
            if (Pm(c, PRM_CORE_NO_TRINKET_SAP) > 0.5f && ai::pvp::IsSapped(bot))
                return true;
            // melee: Berserker Rage breaks a fear it is usable in
            if (def->melee && def->melee->kit->antiFear && bot->HasAuraType(SPELL_AURA_MOD_FEAR) &&
                Cast(c, bot, def->melee->kit->antiFear, "anti-fear (break)", true))
                return true;
            // a stunned mage with an enemy on it Blinks out (Blink removes stuns) before spending the trinket
            if (MageIceBlockControlled(c))
                return true;
            // warlock.pet_r 1 (Fable S8): the felhunter keeps working while its warlock is in CC (Spell Lock, Devour)
            if (bot->getClass() == CLASS_WARLOCK && (uint32(Pm(c, PRM_WARLOCK_PET_R)) & 1u))
                LockPet(c);
            if (CasterWhileControlled(c))
                return true;
            // shadow.fable SF_DISP (SpecPriestShadow.h): a stunned Shadow priest under attack uses Dispersion before the trinket
            if (ShadowWhileControlled(c))
                return true;
            // druid.feral bit 32 (Feral R1): Barkskin inside a stun / fear, Berserk out of a long fear (SpecDruidFeral.h)
            if (FeralControlled(c))
                return true;
            // druid.resto bit 16 / druid.balance bit 2 (Druid R1): Barkskin inside a stun / fear (SpecDruidResto.h)
            if (DruidCasterControlled(c))
                return true;
            // dk.r1 bit 16 (DK R1): Icebound Fortitude inside a stun, before the medallion (SpecDkUnholy.h)
            if (DkControlled(c))
                return true;
            // enh.r1 bit 8 (SHAMAN_DPS_R1.md): Shamanistic Rage inside a stun with an enemy on us (SpecShamanEnh.h)
            if (EnhControlled(c))
                return true;
            // rogue-priest TEMP arm (disc.team / team bit 262144): Pain Suppression on ourselves inside a stun when the
            // core marks it usable while stunned (owner, live13: Disc priests "stood and took" a rogue's stun chain)
            if (bot->getClass() == CLASS_PRIEST && AiFactory::GetPlayerSpecTab(bot) == 0 && (DiscTeamX(c) & 262144u) &&
                Hp(bot) < 70.0f && bot->HasAuraType(SPELL_AURA_MOD_STUN))
                if (uint32 ps = Rank(c, P_PAINSUP))
                    if (SpellInfo const* psi = sSpellMgr->GetSpellInfo(ps))
                        if (psi->HasAttribute(SPELL_ATTR5_ALLOW_WHILE_STUNNED) && Cast(c, bot, P_PAINSUP, "pain suppression (stunned)", true))
                            return true;
            // disc.guard bit 4 (Disc R2): we are stunned and the partner is in danger (an enemy DPS on it while it is
            // CC'd or under a burst cooldown, or it is below 50%) - Glyph of Pain Suppression lets us cast it on the
            // partner through our own stun; that keeps the trinket (BreakCc below spends it only when this cannot go out)
            if (bot->getClass() == CLASS_PRIEST && AiFactory::GetPlayerSpecTab(bot) == 0 && (uint32(Pm(c, PRM_DISC_GUARD)) & 4u) &&
                c.partner && c.partner != bot && bot->HasAuraType(SPELL_AURA_MOD_STUN) && Hp(c.partner) < Pm(c, PRM_DISC_GUARD_PS_HP) &&
                !bot->HasAuraType(SPELL_AURA_MOD_SILENCE) && !bot->HasAuraType(SPELL_AURA_MOD_PACIFY_SILENCE))
                if (DiscAllyDanger(c, c.partner) || (Hp(c.partner) < 50.0f && !DamageImmune(c.partner) && !c.partner->HasAura(P_PAINSUP)))
                    if (uint32 ps = Rank(c, P_PAINSUP))
                        if (SpellInfo const* psi = sSpellMgr->GetSpellInfo(ps))
                            if (psi->HasAttribute(SPELL_ATTR5_ALLOW_WHILE_STUNNED) &&
                                Cast(c, c.partner, P_PAINSUP, "guard: pain suppression (through our stun)", true))
                                return true;
            BreakCc(c);
            return true;
        }
        if (s.st == St::Controlled)
        {
            s.st = St::None;
            s.ctrlEndMs = c.now;  // (hunter.vs_melee HM_DETER: Deterrence right after the stun)
        }

        // v108: a mounted bot casts nothing (Player::CastSpell fails mounted, melee swings do not happen): the playerbots
        // engine mounts before the fight (world start 25 yd apart) and the brain then chased mounted for the whole
        // fight (v106 world warrior mirror: 5-26, rounds with 35 s of "chase stick" at 100 rage and no cast). Dismount
        // at once for ranged / healers, within 25 yd of the nearest enemy for melee (the mount speed closes the gap).
        if (bot->IsMounted() && !bot->IsFlying())
        {
            float nearest = 1000.0f;
            for (Player* e : c.enemies)
                nearest = std::min(nearest, Dist(bot, e));
            if (def->role != Role::Melee || nearest < 25.0f)
            {
                bot->RemoveAurasByType(SPELL_AURA_MOUNTED);
                Act(c, "dismount");
            }
        }

        // duel area guard: knocked / charged / kited past br + 6 yd (flee countdown starts at 50) - walk back in
        // first; instant casts still go out from the role tick below only once we are inside again
        // mv7: once the countdown runs, the core cancels it only within 40 yd of the flag - walk back to there, not just to
        // br + 6 (Blood DK feared past 50 by a priest kiting at 41 yd: back to 42, chased on at 41, "fled" 10 s later)
        float flagD = bot->GetDistance2d(c.bx, c.by);
        bool outOfBounds = bot->duel && bot->duel->OutOfBoundsTime && flagD > 37.0f;
        if (c.bounded && (flagD > c.br + 6.0f || outOfBounds) && !Rooted(bot))
        {
            float a = std::atan2(bot->GetPositionY() - c.by, bot->GetPositionX() - c.bx);
            float x = c.bx + std::cos(a) * (c.br - 10.0f), y = c.by + std::sin(a) * (c.br - 10.0f), z = bot->GetPositionZ();
            float gz;
            if (PointOk(bot, x, y, gz))
                z = gz;
            MoveTo(c, x, y, z, "back into duel area");
            return true;
        }

        // professions (core.prof_use): glove / boot / belt use effects, bomb stun, Lifeblood (brain/Professions.h)
        if (ProfTick(c))
            return true;

        // core.racial (Racial.h): Shadowmeld / Arcane Torrent / War Stomp / caster Blood Fury, Berserking, Escape
        // Artist / Stoneform
        if (RacialTick(c, def->role == Role::Melee, def->role == Role::Healer))
            return true;

        // core.arena_unstuck (Core.h): stuck on a ledge above the team (Dalaran Sewers start) - jump down
        if (ArenaUnstuck(c))
            return true;
        // core.ds_pipe_ban / core.no_enemy_move (Core.h, owner 2026-12-02): nobody stays in a Dalaran start pipe, and
        // with no enemy seen nobody waits at the start
        if (DalaranPipeBan(c) || NoEnemyMove(c))
            return true;

        // team.cc_chain (TeamChain.h): the next CC on an enemy that just broke ours with its trinket
        {
            Kit const* kit = def->role == Role::Ranged ? def->ranged->kit
                             : def->role == Role::Healer ? def->healer->kit
                                                         : def->melee->kit;
            if (TeamOpenerHold(c))
                return true;
            if (TeamCalls(c, kit))
                return true;
            if (TeamCcChain(c, kit))
                return true;
            if (TeamLockdown(c))
                return true;
            TeamTremorKill(c);  // team.tremor_kill: the demon's order only, the tick goes on
            if (TeamPetPeel(c))
                return true;
        }

        // Enhancement Shamanistic Rage (off-GCD) before any movement step (SpecShamanEnh.h EnhRage)
        if (bot->getClass() == CLASS_SHAMAN && c.s->tab == 1)
            EnhRage(c);

        // team.leash / team.healer_range (Cohesion.h)
        if (where == Where::Arena && CohesionStep(c))
            return true;

        switch (def->role)
        {
            case Role::Ranged:
                RangedTick(c, *def->ranged);
                break;
            case Role::Healer:
                HealerTick(c, *def->healer);
                break;
            case Role::Melee:
                MeleeTick(c, *def->melee);
                break;
        }
        return true;
    }
}

namespace Brain
{
    void LoadConfig()
    {
        BrainImpl::g_enabled = sConfigMgr->GetOption<bool>("BotTactics.Brain.Enable", false);
        BrainImpl::g_meleeEnabled = sConfigMgr->GetOption<bool>("BotTactics.Brain.Melee", false);
        BrainImpl::g_lockMatchPet = sConfigMgr->GetOption<bool>("BotTactics.Brain.WarlockMatchupPet", true);
        // arena team coordinator bits (brain/Team.h): 1 burst sync, 2 CC chain / discipline, 4 healer peel, 8 LOS
        BrainImpl::g_teamCfg = sConfigMgr->GetOption<uint32>("BotTactics.Brain.Team", 160);
        // a real player's group in world PvP / battlegrounds plays as a team (brain/Team.h group mode)
        BrainImpl::g_groupTeamOn = sConfigMgr->GetOption<bool>("BotTactics.Group.Team.Enable", false);
        BrainImpl::g_groupTeamBits = sConfigMgr->GetOption<uint32>("BotTactics.Group.Team.Bits", 3589);
        // outside arenas (each default 0): duels, open-world PvP, battlegrounds - only while the bot itself fights an
        // enemy player; PvE / dungeons / no enemy player = playerbots as always
        BrainImpl::g_duelOn = sConfigMgr->GetOption<bool>("BotTactics.Brain.Duel", false);
        BrainImpl::g_worldOn = sConfigMgr->GetOption<bool>("BotTactics.Brain.WorldPvp", false);
        BrainImpl::g_bgOn = sConfigMgr->GetOption<bool>("BotTactics.Brain.Bg", false);
        // the master's commands in a group (party "attack" / skull = the brain's kill target; follow / stay / flee /
        // passive / runaway are played by playerbots as without the brain)
        BrainImpl::g_prebuffArena = sConfigMgr->GetOption<bool>("BotTactics.Prebuff.Arena", true);
        BrainImpl::g_prebuffBg = sConfigMgr->GetOption<bool>("BotTactics.Prebuff.Bg", true);
        BrainImpl::g_obey = sConfigMgr->GetOption<bool>("BotTactics.Brain.ObeyMaster", true);
        // tunable numbers (brain/Params.h): built-in defaults + BotTactics.Brain.Params items
        std::string params = sConfigMgr->GetOption<std::string>("BotTactics.Brain.Params", "", false);
        {
            std::lock_guard<std::mutex> lock(BrainImpl::g_prmLock);
            BrainImpl::PrmFill(0, 0);
            std::string err = BrainImpl::PrmApply(0, params);
            BrainImpl::g_prmText[0] = params;
            if (!err.empty())
                LOG_ERROR("module", "mod-bot-tactics: BotTactics.Brain.Params:{}", err);
            if (!params.empty())
                LOG_INFO("module", "mod-bot-tactics: brain params (config): {}", BrainImpl::PrmReport(0));
        }
    }

    std::string SetBenchParams(int side, std::string const& items)
    {
        if (side < 0 || side > 1)
            return " bad side";
        uint32 set = uint32(side) + 1;
        std::lock_guard<std::mutex> lock(BrainImpl::g_prmLock);
        BrainImpl::PrmFill(set, 0);
        BrainImpl::g_prmText[set] = items;
        std::string err = BrainImpl::PrmApply(set, items);
        if (!err.empty())
            BrainImpl::PrmFill(set, 0);
        return err;
    }

    void SetParamSide(ObjectGuid guid, int side)
    {
        std::lock_guard<std::mutex> lock(BrainImpl::g_prmLock);
        if (side < 0 || side > 1)
            BrainImpl::g_prmSide.erase(guid.GetRawValue());
        else
            BrainImpl::g_prmSide[guid.GetRawValue()] = uint8(side + 1);
        BrainImpl::g_anyPrmSide = !BrainImpl::g_prmSide.empty();
    }

    std::string ParamsReport(int set)
    {
        if (set < 0 || set >= int(BrainImpl::PRM_SETS))
            return "";
        std::lock_guard<std::mutex> lock(BrainImpl::g_prmLock);
        return BrainImpl::PrmReport(uint32(set));
    }

    void Install()
    {
        g_btBrainHook = &BrainImpl::Hook;
        PlayerbotAI::chatCommandHook = &BrainImpl::OnChatCommand;
        if (!BrainImpl::g_seenBuilt.load())
            BrainImpl::BuildSeen();
        LOG_INFO("module", "mod-bot-tactics: PvP brain hook installed (BotTactics.Brain.Enable = {}, Melee = {}, Duel = {}, WorldPvp = {}, Bg = {}).",
                 BrainImpl::g_enabled.load() ? 1 : 0, BrainImpl::g_meleeEnabled.load() ? 1 : 0, BrainImpl::g_duelOn.load() ? 1 : 0,
                 BrainImpl::g_worldOn.load() ? 1 : 0, BrainImpl::g_bgOn.load() ? 1 : 0);
    }

    bool Enabled() { return BrainImpl::g_enabled; }
    void SetEnabled(bool on) { BrainImpl::g_enabled = on; }

    void SetOverride(ObjectGuid guid, int state)
    {
        std::lock_guard<std::mutex> lock(BrainImpl::g_ovLock);
        if (state < 0)
            BrainImpl::g_overrides.erase(guid.GetRawValue());
        else
            BrainImpl::g_overrides[guid.GetRawValue()] = state;
        BrainImpl::g_anyOverride = !BrainImpl::g_overrides.empty();
        if (state < 0)
            SetParamSide(guid, -1);  // a released bench fighter is back on the config numbers
    }

    void ClearOverrides()
    {
        std::lock_guard<std::mutex> lock(BrainImpl::g_ovLock);
        BrainImpl::g_overrides.clear();
        BrainImpl::g_anyOverride = false;
        std::lock_guard<std::mutex> plock(BrainImpl::g_prmLock);
        BrainImpl::g_prmSide.clear();
        BrainImpl::g_anyPrmSide = false;
    }

    void OnSpellCast(Player* p, uint32 spellId) { BrainImpl::SeenCast(p, spellId); }

    void ForgetSeen(ObjectGuid guid) { BrainImpl::SeenForget(guid.GetRawValue()); }

    void PrepMatchupPet(Player* bot, Player* opponent)
    {
        if (bot && opponent)
            BrainImpl::LockMatchupPet(bot, {opponent}, true);
    }

    std::string Status()
    {
        std::ostringstream o;
        size_t ov;
        {
            std::lock_guard<std::mutex> lock(BrainImpl::g_ovLock);
            ov = BrainImpl::g_overrides.size();
        }
        o << "brain " << (BrainImpl::g_enabled ? "on" : "off") << ", melee " << (BrainImpl::g_meleeEnabled ? "on" : "off")
          << ", duel " << (BrainImpl::g_duelOn ? "on" : "off") << ", world " << (BrainImpl::g_worldOn ? "on" : "off")
          << ", bg " << (BrainImpl::g_bgOn ? "on" : "off") << ", overrides " << ov << ", active outside arenas "
          << BrainImpl::g_activeCount.load() << ", active ticks " << BrainImpl::g_activeTicks.load();
        return o.str();
    }
}
