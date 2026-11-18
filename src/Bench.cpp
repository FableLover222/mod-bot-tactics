/*
 * mod-bot-tactics - self-test bench: bot vs bot duels with metrics.
 *
 *   .bench duel <class[:tab[p]]> <class[:tab[p]]> [rounds=10] [season=1] [pvpMask] [lanes=1]
 *   .bench arena ...   (arena bench, ArenaBench.cpp; status/stop cover it, one bench at a time)
 *   .bench status
 *   .bench telemetry on|off|status   (PvP behaviour telemetry, PvpTelemetry.cpp)
 *   .bench stop
 *
 * Fighters are taken from the playerbots addclass pool (Alliance), logged in masterless, levelled
 * to 80, given the requested talent tab and a fixed PvP season set (mod-arena-roster gear), so
 * both sides are reproducible between runs. Each round: revive, full health/power, cooldowns and
 * arena auras reset, teleport to the bench spot, wait, then side A challenges side B to a duel.
 * Results go to <LogsDir>/bench_<stamp>.csv plus a summary in Server.log ("module" logger).
 *
 * Lanes: with N lanes, N independent fighter pairs (distinct characters) duel in parallel, lane i
 * on flat open ground near the bench spot (PlaceLanes: the line bench spot + i * LaneSpacing along Y first,
 * real ground z per lane). Each lane
 * has its own state machine and metrics; the lanes share one round counter (a lane claims a round
 * before setting it up), one CSV (extra "lane" column) and one summary line. A lane whose fighter
 * goes offline is aborted on its own; the run only aborts when no lane is left.
 *
 * Threading: the state machine runs on the world thread (WorldScript::OnUpdate, never concurrent
 * with map updates). Metric hooks fire on map threads and only touch atomics.
 */

#include "Chat.h"
#include "CommandScript.h"
#include "Config.h"
#include "GameObject.h"
#include "Log.h"
#include "Map.h"
#include "MapMgr.h"
#include "ObjectAccessor.h"
#include "Pet.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "SharedDefines.h"
#include "WorldPacket.h"
#include "WorldSession.h"
#include "Opcodes.h"
#include "Spell.h"
#include "SpellAuras.h"
#include "SpellAuraEffects.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "DBCStores.h"

#include "ArenaBench.h"
#include "BgBench.h"
#include "ArenaRosterGear.h"
#include "BotTactics.h"
#include "FightRecorder.h"
#include "PremadeSpec.h"
#include "PvpLoadout.h"
#include "PvpTelemetry.h"
#include "PlayerbotAI.h"
#include "PlayerbotAIConfig.h"
#include "PlayerbotFactory.h"
#include "Playerbots.h"
#include "RandomPlayerbotMgr.h"

#include <algorithm>
#include <atomic>
#include "brain/Brain.h"

#include <cctype>
#include <ctime>
#include <fstream>
#include <sstream>
#include <map>
#include <mutex>
#include <set>
#include <tuple>
#include <vector>

using namespace Acore::ChatCommands;

namespace
{
    struct ClassDef
    {
        char const* name;
        uint8 cls;
        uint8 defaultTab;
    };

    // Default talent tab per class: a common PvP spec for each.
    ClassDef const CLASS_DEFS[] = {
        {"warrior", CLASS_WARRIOR, 0},      {"paladin", CLASS_PALADIN, 2}, {"hunter", CLASS_HUNTER, 1},
        {"rogue", CLASS_ROGUE, 0},          {"priest", CLASS_PRIEST, 0},   {"dk", CLASS_DEATH_KNIGHT, 2},
        {"deathknight", CLASS_DEATH_KNIGHT, 2}, {"shaman", CLASS_SHAMAN, 1}, {"mage", CLASS_MAGE, 2},
        {"warlock", CLASS_WARLOCK, 0},      {"druid", CLASS_DRUID, 0},
    };

    struct SideSpec
    {
        uint8 cls = 0;
        uint8 tab = 0;      // talent tree (gear, labels)
        uint8 premade = 0;  // playerbots premade build index for InitTalentsBySpecNo
        bool pvp = false;   // "p" suffix resolved to a PvP premade
        std::string name;

        // "hunter:1" / "hunter:1p" (CSV, telemetry, logs)
        std::string Label() const { return name + ":" + std::to_string(tab) + (pvp ? "p" : ""); }
        // "hunter1" / "hunter1p" (file names)
        std::string FileTag() const { return name + std::to_string(tab) + (pvp ? "p" : ""); }
    };

    // Healing talent trees: priest Discipline / Holy, paladin Holy, shaman Restoration, druid Restoration.
    static bool IsHealerSpec(SideSpec const& s)
    {
        switch (s.cls)
        {
            case CLASS_PRIEST: return s.tab == 0 || s.tab == 1;
            case CLASS_PALADIN: return s.tab == 0;
            case CLASS_SHAMAN: return s.tab == 2;
            case CLASS_DRUID: return s.tab == 2;
            default: return false;
        }
    }

    // Parses "<tab>[p|e]" or "p" / "e" after the colon (tab -1 = class default). pvp: 1 = "p" (the tree's PvP premade),
    // 0 = "e" (its PvE premade), -1 = neither (BotTactics.PvpLoadout.Bench decides, default PvP). False on bad syntax.
    bool ParseTabSuffix(std::string t, int& tab, int& pvp)
    {
        tab = -1;
        pvp = -1;
        if (!t.empty() && (t.back() == 'p' || t.back() == 'e'))
        {
            pvp = t.back() == 'p' ? 1 : 0;
            t.pop_back();
        }
        if (t.empty())
            return pvp >= 0;
        if (t.size() != 1 || t[0] < '0' || t[0] > '2')
            return false;
        tab = t[0] - '0';
        return true;
    }

    // Sets out.premade: the tree's PvE build (index = tree) or, for "p", its PvP build. Falls back
    // to the PvE build with a warning when the config has no PvP build for the tree.
    void ResolvePremade(SideSpec& out, bool wantPvp)
    {
        out.premade = out.tab;
        out.pvp = false;
        if (!wantPvp)
            return;
        std::string how;
        int n = BotTacticsPremade::ResolvePvpPremade(out.cls, out.tab, &how);
        if (n < 0)
        {
            LOG_WARN("module", "[Bench] {}:{}p: no PvP premade found for this tree, using PvE premade {} '{}'",
                     out.name, uint32(out.tab), uint32(out.tab), BotTacticsPremade::Name(out.cls, out.tab));
            return;
        }
        out.premade = uint8(n);
        out.pvp = true;
        LOG_INFO("module", "[Bench] {}:{}p -> premade {} '{}' (by {})", out.name, uint32(out.tab), n,
                 BotTacticsPremade::Name(out.cls, uint32(n)), how);
    }

    struct SideStats
    {
        std::atomic<uint64> dmg{0};
        std::atomic<uint64> heal{0};
        std::atomic<uint32> casts{0};
        std::atomic<uint32> interrupts{0};
        std::atomic<uint32> cc{0};
        std::atomic<uint32> trinket{0};

        void Reset()
        {
            dmg = 0; heal = 0; casts = 0; interrupts = 0; cc = 0; trinket = 0;
        }
    };

    enum class St
    {
        Idle,
        LoggingIn,
        Prep,
        Setup,
        Settle,
        Challenge,
        Fight,
    };

    char const* StName(St s)
    {
        switch (s)
        {
            case St::Idle: return "idle";
            case St::LoggingIn: return "logging in";
            case St::Prep: return "preparing";
            case St::Setup: return "round setup";
            case St::Settle: return "settling";
            case St::Challenge: return "challenging";
            case St::Fight: return "fighting";
        }
        return "?";
    }

    constexpr uint32 SPELL_DUEL = 7266;
    constexpr uint32 MAX_LANES = 10;
    constexpr uint64 CC_MECHANIC_MASK =
        (1ULL << MECHANIC_CHARM) | (1ULL << MECHANIC_DISORIENTED) | (1ULL << MECHANIC_FEAR) |
        (1ULL << MECHANIC_ROOT) | (1ULL << MECHANIC_SILENCE) | (1ULL << MECHANIC_SLEEP) |
        (1ULL << MECHANIC_STUN) | (1ULL << MECHANIC_FREEZE) | (1ULL << MECHANIC_KNOCKOUT) |
        (1ULL << MECHANIC_POLYMORPH) | (1ULL << MECHANIC_BANISH) | (1ULL << MECHANIC_HORROR) |
        (1ULL << MECHANIC_SAPPED);

    // --- shared with hooks (map threads), one per lane ---
    struct LaneShared
    {
        std::atomic<uint64> raw[2]{{0}, {0}};
        std::atomic<bool> live{false};
        std::atomic<bool> duelStarted{false};
        std::atomic<bool> duelEnded{false};
        std::atomic<uint64> winnerRaw{0};
        std::atomic<int> endType{-1};
        std::atomic<uint32> liveSinceMs{0}; // getMSTime() when the round went live (healer dampening clock)
        SideStats stats[2];

        void ResetRound()
        {
            live = false;
            duelStarted = false;
            duelEnded = false;
            winnerRaw = 0;
            endType = -1;
            stats[0].Reset();
            stats[1].Reset();
        }
    };

    LaneShared g_lanes[MAX_LANES];
    std::atomic<uint32> g_laneCount{0}; // lanes the hooks scan; 0 = bench idle
    // Healer dampening (BotTactics.Bench.HealerDampening): set at bench start when a healer spec is in the pairing.
    // From 120 s into a round all healing done or received by a fighter of that lane drops 10% per 30 s (-10% at 120 s,
    // -100% at 390 s). Bench duel / world rounds only - live play never registers lanes.
    std::atomic<bool> g_healerDamp{false};

    uint32 DampeningPct(LaneShared const& sh)
    {
        uint32 el = getMSTimeDiff(sh.liveSinceMs.load(), getMSTime());
        if (el < 120000)
            return 0;
        return std::min<uint32>(100, 10 * ((el - 120000) / 30000 + 1));
    }

    // --- world thread only ---
    struct Lane
    {
        St st = St::Idle;
        uint32 stMs = 0;
        uint32 loginRearmMs = 0;
        ObjectGuid guid[2];
        float x = 0.0f;  // lane centre (duel flag); x / z from PlaceLanes (real ground, flat around the spot)
        float y = 0.0f;
        float z = 0.0f;
        uint32 done = 0; // rounds recorded by this lane (drives side / challenger alternation)
        uint32 tries = 0;
        bool claimed = false; // holds one slot of the shared round counter
        bool spread = false;  // moved apart to the start gap during this round's duel countdown
        ObjectGuid holdGuid;  // first-mover fairness: this fighter's AI is held over the duel start (random side)
        bool dbgLogged = false; // DebugStats lines written for this round (Settle passes TopUp every tick)
        bool spotChecked = false; // lane spots checked for ground (a lane over a drop never started a duel)
        uint32 spotMoves = 0;     // lane shifted along Y because the fighters did not land on the same level
        float sx[2] = {0.0f, 0.0f}; // v111: this round's start x of fighter a / b (y = y)
        uint32 misplaced = 0;     // v111: re-teleports because a fighter was not at its start spot
        uint32 leashMs = 0;       // world round: L.stMs of the last leash teleport back to the start spots
        bool invalidLogged = false; // world round: "not a valid attack target" diagnostics written
        uint32 places = 0;        // v97: lane-start placements right before this round's duel request
        uint32 placeMs = 0;       // L.stMs of the last placement
        bool recording = false;
        bool loggedOut = false;
        std::string endReason;
    };

    struct BenchState
    {
        bool running = false;
        SideSpec spec[2];
        Lane lanes[MAX_LANES];
        uint32 laneCount = 1;
        uint32 rounds = 10;
        uint32 round = 0;   // rounds recorded (all lanes)
        uint32 claimed = 0; // rounds claimed (recorded + in progress)
        uint32 season = 1;
        uint32 wins[2] = {0, 0};
        uint32 draws = 0;
        uint32 noStart = 0;
        uint32 fled[2] = {0, 0}; // rounds ended by DUEL_FLED, per side that left the duel area (not counted as a win)
        uint64 sumDurMs = 0;
        uint64 sumDmg[2] = {0, 0};
        uint64 sumHeal[2] = {0, 0};
        uint32 sumInt[2] = {0, 0};
        uint32 sumCc[2] = {0, 0};
        uint32 sumTrinket[2] = {0, 0};
        std::string csvPath;
        std::ofstream csv;
        uint32 mapId = 1;
        float x = 16226.0f, y = 16257.0f, z = 13.2f, gap = 24.0f, laneSpacing = 40.0f;
        float startGap = 25.0f; // distance the fighters are moved to during the 3 s duel countdown (0 = stay at gap)
        uint32 timeoutMs = 150000;
        int pvpMask = -1;
        // v113 pairing rotation (BotTactics.Bench.RotatePairs): fixed lane pairs gave per-character outcomes (a mirror
        // lane's side A always won). Each round a lane takes its B fighter from a shared pool, preferred one
        // = original B of lane (lane + rounds done) % lanes. Mirrors (same spec label on both sides)
        // pool all 2N characters and give side A to the one that has been A less often.
        bool rotate = false;
        bool mirror = false;
        std::vector<ObjectGuid> poolOrder; // all pool characters in their original order
        std::vector<bool> poolFree;        // parallel to poolOrder
        std::map<uint64, uint32> aRounds;  // mirror: rounds a character fought as side A
        bool debugStats = false;           // BotTactics.Bench.DebugStats: live stats + auras per fighter before each round
        float worldLeash = 60.0f;          // BotTactics.Bench.WorldLeash: world round leash radius from the start spots (0 = off)
    } g;

    // BotTactics.Bench.DebugBreakdown (off by default): damage done and healing received per side and spell over the
    // whole run, logged after the "done" line. The spell of a hit comes from the core's pre-mitigation hooks
    // (ModifySpellDamageTaken / ModifyPeriodicDamageAurasTick / ModifyMeleeDamage = spell 0 / ModifyHealReceived), which
    // run on the same thread right before the final OnDamage / OnHeal of the same pair of units.
    struct BdKey
    {
        int side;
        int kind;  // 0 = damage done to the other side (pet included), 1 = healing received (any healer)
        uint32 spell;
        bool operator<(BdKey const& o) const { return std::tie(side, kind, spell) < std::tie(o.side, o.kind, o.spell); }
    };
    std::atomic<bool> g_bdOn{false};
    std::mutex g_bdMx;
    std::map<BdKey, std::pair<uint64, uint32>> g_bd;
    struct BdPending
    {
        Unit* x = nullptr;
        Unit* y = nullptr;
        uint32 spell = 0;
    };
    thread_local BdPending t_bd;
    uint32 const BD_UNKNOWN = 0xFFFFFFFFu;

    void BdNote(Unit* x, Unit* y, uint32 spell)
    {
        if (g_bdOn.load(std::memory_order_relaxed))
            t_bd = {x, y, spell};
    }

    uint32 BdTake(Unit* x, Unit* y)
    {
        BdPending p = t_bd;
        t_bd = {};
        if ((p.x == x && p.y == y) || (p.x == y && p.y == x))
            return p.spell;
        return BD_UNKNOWN;
    }

    void BdAdd(int side, int kind, uint32 spell, uint32 amount)
    {
        std::lock_guard<std::mutex> lk(g_bdMx);
        auto& e = g_bd[BdKey{side, kind, spell}];
        e.first += amount;
        ++e.second;
    }

    // Returns lane * 2 + side for a fighter (or its pet), -1 otherwise. Called from map threads.
    int FighterOf(Unit* u)
    {
        uint32 n = std::min<uint32>(g_laneCount.load(), MAX_LANES);
        if (!n || !u)
            return -1;
        Player* p = u->GetCharmerOrOwnerPlayerOrPlayerItself();
        if (!p)
            return -1;
        uint64 raw = p->GetGUID().GetRawValue();
        if (!raw)
            return -1;
        for (uint32 l = 0; l < n; ++l)
            for (int s = 0; s < 2; ++s)
                if (raw == g_lanes[l].raw[s].load())
                    return int(l * 2 + s);
        return -1;
    }

    bool ParseSide(std::string s, SideSpec& out)
    {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
        std::string clsName = s;
        int tab = -1;
        int pvp = -1;
        if (size_t colon = s.find(':'); colon != std::string::npos)
        {
            clsName = s.substr(0, colon);
            if (!ParseTabSuffix(s.substr(colon + 1), tab, pvp))
                return false;
        }
        for (ClassDef const& d : CLASS_DEFS)
        {
            if (clsName == d.name)
            {
                out.cls = d.cls;
                out.tab = tab >= 0 ? uint8(tab) : d.defaultTab;
                out.name = d.name;
                // In PvP bots fight with PvP talents: the PvP premade unless "e" (or BotTactics.PvpLoadout.Bench = 0).
                ResolvePremade(out, pvp > 0 || (pvp < 0 && PvpLoadout::Cfg().bench));
                return true;
            }
        }
        return false;
    }

    // Appends up to `count` addclass characters of `cls` (lowest guid first) that are not in `used`.
    // Returns how many were found; also adds them to `used`.
    uint32 PickBots(uint8 cls, uint32 count, std::vector<ObjectGuid>& used, std::vector<ObjectGuid>& out)
    {
        uint8 key = RandomPlayerbotMgr::GetTeamClassIdx(true, cls);
        std::vector<ObjectGuid> cands(sRandomPlayerbotMgr.addclassCache[key].begin(),
                                      sRandomPlayerbotMgr.addclassCache[key].end());
        std::sort(cands.begin(), cands.end(),
                  [](ObjectGuid const& a, ObjectGuid const& b) { return a.GetCounter() < b.GetCounter(); });
        uint32 found = 0;
        for (ObjectGuid const& gd : cands)
        {
            if (found >= count)
                break;
            if (std::find(used.begin(), used.end(), gd) != used.end())
                continue;
            used.push_back(gd);
            out.push_back(gd);
            ++found;
        }
        return found;
    }

    uint32 PoolSize(uint8 cls)
    {
        return uint32(sRandomPlayerbotMgr.addclassCache[RandomPlayerbotMgr::GetTeamClassIdx(true, cls)].size());
    }

    void Say(std::string const& msg)
    {
        LOG_INFO("module", "[Bench] {}", msg);
    }

    std::string LaneTag(uint32 l)
    {
        return "lane " + std::to_string(l + 1);
    }

    // World rounds (mask 1024): the FFA flag on the fighter AND its pets / guardians, like Player::UpdateFFAPvPState.
    // The flag was set on the players only: Unit::_IsValidAttackTarget checks the attacker's own FFA flag
    // ("IsFFAPvP() && target->IsFFAPvP()"), so a pet was no valid attacker of the unflagged-PvP enemy - PetAI::
    // _needToStop dropped every attack and the pet went back to its owner (melee agent mv16: 0 of 6 world rounds with
    // the hunter pet > 5 yd from the hunter, 6 of 6 in duels; old AI and brain alike). Returns true if anything changed.
    bool SetWorldFfa(Player* p, bool on)
    {
        bool changed = false;
        auto apply = [&](Unit* u)
        {
            if (u->HasByteFlag(UNIT_FIELD_BYTES_2, 1, UNIT_BYTE2_FLAG_FFA_PVP) == on)
                return;
            if (on)
                u->SetByteFlag(UNIT_FIELD_BYTES_2, 1, UNIT_BYTE2_FLAG_FFA_PVP);
            else
                u->RemoveByteFlag(UNIT_FIELD_BYTES_2, 1, UNIT_BYTE2_FLAG_FFA_PVP);
            changed = true;
        };
        apply(p);
        for (Unit* controlled : p->m_Controlled)
            if (controlled && controlled->IsInWorld())
                apply(controlled);
        return changed;
    }

    void StopRecording(uint32 l, std::string const& result, uint64 durMs);

    // v113: spells of talents the character does NOT have in its active spec (rank spells, their higher ranks
    // learned at trainers, spells the talent teaches) are left over in character_spell from earlier specs, e.g. arms
    // bench warriors that once were prot keep Last Stand / Shockwave / Concussion Blow / Vigilance / Devastate and use
    // them. That made mirror lanes per-character fixed (lane 2 side A always won). Removes them; returns the count.
    uint32 PurgeForeignTalentSpells(Player* p)
    {
        std::set<uint32> drop;
        uint8 spec = p->GetActiveSpec();
        auto addChain = [&drop](uint32 spell)
        {
            if (!spell)
                return;
            for (uint32 s = sSpellMgr->GetFirstSpellInChain(spell); s; s = sSpellMgr->GetNextSpellInChain(s))
                drop.insert(s);
            drop.insert(spell);
        };
        for (uint32 i = 0; i < sTalentStore.GetNumRows(); ++i)
        {
            TalentEntry const* t = sTalentStore.LookupEntry(i);
            if (!t)
                continue;
            TalentTabEntry const* tab = sTalentTabStore.LookupEntry(t->TalentTab);
            if (!tab || !(tab->ClassMask & p->getClassMask()))
                continue;
            bool have = false;
            for (uint32 r = 0; r < MAX_TALENT_RANK; ++r)
                if (t->RankID[r] && p->HasTalent(t->RankID[r], spec))
                    have = true;
            if (have)
                continue;
            for (uint32 r = 0; r < MAX_TALENT_RANK; ++r)
            {
                uint32 sp = t->RankID[r];
                if (!sp)
                    continue;
                addChain(sp);
                if (SpellInfo const* info = sSpellMgr->GetSpellInfo(sp))
                    for (uint8 e = 0; e < MAX_SPELL_EFFECTS; ++e)
                        if (info->Effects[e].Effect == SPELL_EFFECT_LEARN_SPELL)
                            addChain(info->Effects[e].TriggerSpell);
            }
        }
        uint32 n = 0;
        for (uint32 sp : drop)
            if (p->HasSpell(sp))
            {
                p->removeSpell(sp, SPEC_MASK_ALL, false);
                ++n;
            }
        return n;
    }

    // v113: Randomize() puts random gear into the bags (InitInventory: ICC 264-284 pieces on the light benches),
    // EquipSeason replaces only the equipped items, and the bot's equip-upgrade logic then swapped the better bag
    // pieces back on during round 1 (gear probe: ret with Glorenzelg 284 + ICC trinkets after round 1, season set
    // in the bags). Destroys every weapon / armor item that is not equipped. Returns the count.
    uint32 DestroyBagGear(Player* p)
    {
        uint32 n = 0;
        auto zap = [&](uint8 bag, uint8 slot)
        {
            Item* it = p->GetItemByPos(bag, slot);
            if (!it)
                return;
            ItemTemplate const* proto = it->GetTemplate();
            if (proto && (proto->Class == ITEM_CLASS_WEAPON || proto->Class == ITEM_CLASS_ARMOR))
            {
                p->DestroyItem(bag, slot, true);
                ++n;
            }
        };
        for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
            zap(INVENTORY_SLOT_BAG_0, slot);
        for (uint8 bag = INVENTORY_SLOT_BAG_START; bag < INVENTORY_SLOT_BAG_END; ++bag)
            if (Bag* b = p->GetBagByPos(bag))
                for (uint32 slot = 0; slot < b->GetBagSize(); ++slot)
                    zap(bag, uint8(slot));
        return n;
    }

    // Per-side AI switches of the pvp mask for one character (side 0 = A, 1 = B).
    void ApplySide(ObjectGuid gd, int side)
    {
        int m = g.pvpMask;
        BotTactics::SetPvpOverride(gd, m < 0 ? -1 : ((m & (side == 0 ? 1 : 2)) ? 1 : 0));        // "bt pvp"
        PlayerbotAI::SetLegacyPvp(gd, m > 0 && (m & (side == 0 ? 4 : 8)));                       // legacy v22 AI
        Brain::SetOverride(gd, m < 0 ? -1 : ((m & (side == 0 ? 16 : 32)) ? ((m & (side == 0 ? 256 : 512)) ? 2 : 1) : 0));
        Brain::SetParamSide(gd, side);  // brain numbers of this side (pA= / pB= tokens)
    }

    void PoolRelease(ObjectGuid gd)
    {
        for (size_t i = 0; i < g.poolOrder.size(); ++i)
            if (g.poolOrder[i] == gd)
                g.poolFree[i] = true;
    }

    // Takes a free pool character: strict = only the one at index `pref`, else the first free from `pref` on (wraps).
    // Empty guid when none fits.
    ObjectGuid PoolTake(size_t pref, ObjectGuid avoid, bool strict)
    {
        size_t n = g.poolOrder.size();
        for (size_t k = 0; k < (strict ? size_t(1) : n); ++k)
        {
            size_t i = (pref + k) % n;
            if (g.poolFree[i] && g.poolOrder[i] != avoid)
            {
                g.poolFree[i] = false;
                return g.poolOrder[i];
            }
        }
        return ObjectGuid::Empty;
    }

    // Round start (lane just claimed a round): fill the empty fighter slot(s) of the lane from the pool and set
    // the side switches. strict: only the preferred characters (real rotation; concurrent lanes would otherwise just
    // take back their own partner). Returns false when they are not free yet (lane waits; nothing is held meanwhile).
    bool FillFromPool(uint32 l, bool strict)
    {
        Lane& L = g.lanes[l];
        size_t n = g.poolOrder.size();
        if (!n)
            return true;
        if (g.mirror)
        {
            if (L.guid[0].IsEmpty())
                L.guid[0] = PoolTake((2 * l + L.done) % n, ObjectGuid::Empty, strict);
            if (L.guid[1].IsEmpty())
                L.guid[1] = PoolTake((2 * l + 1 + 3 * L.done) % n, L.guid[0], strict);
            if (L.guid[0].IsEmpty() || L.guid[1].IsEmpty())
            {
                if (!L.guid[0].IsEmpty()) { PoolRelease(L.guid[0]); L.guid[0] = ObjectGuid::Empty; }
                if (!L.guid[1].IsEmpty()) { PoolRelease(L.guid[1]); L.guid[1] = ObjectGuid::Empty; }
                return false;
            }
            // side A to the one that was A less often (ties: alternate by the lane's rounds)
            uint32 a0 = g.aRounds[L.guid[0].GetRawValue()], a1 = g.aRounds[L.guid[1].GetRawValue()];
            if (a1 < a0 || (a1 == a0 && (L.done % 2) == 1))
                std::swap(L.guid[0], L.guid[1]);
            ++g.aRounds[L.guid[0].GetRawValue()];
        }
        else if (L.guid[1].IsEmpty())
        {
            L.guid[1] = PoolTake((l + L.done) % n, ObjectGuid::Empty, strict);
            if (L.guid[1].IsEmpty())
                return false;
        }
        g_lanes[l].raw[0] = L.guid[0].GetRawValue();
        g_lanes[l].raw[1] = L.guid[1].GetRawValue();
        ApplySide(L.guid[0], 0);
        ApplySide(L.guid[1], 1);
        return true;
    }

    // Round end: give the lane's rotating fighter(s) back to the pool.
    void ReturnToPool(uint32 l)
    {
        Lane& L = g.lanes[l];
        if (!g.rotate || g.poolOrder.empty())
            return;
        for (int s = (g.mirror ? 0 : 1); s < 2; ++s)
        {
            if (L.guid[s].IsEmpty())
                continue;
            PoolRelease(L.guid[s]);
            L.guid[s] = ObjectGuid::Empty;
            g_lanes[l].raw[s] = 0;
        }
    }

    // BotTactics.Bench.DebugStats (off by default): one "stats" and one "auras" line per fighter right before the duel
    // request, so a per-character edge (persisted auras, leftover gear or spells) can be diffed between fighters, lanes
    // and benches. Auras: spellId[xstacks][:remaining s][p = passive][@ = cast by someone else], pet auras after "pet".
    void DebugFighterStats(uint32 l, Player* p, int side)
    {
        if (!g.debugStats || !p)
            return;
        auto f1 = [](float v) { char buf[32]; snprintf(buf, sizeof(buf), "%.1f", v); return std::string(buf); };
        std::string spCrit;
        for (uint8 sc = SPELL_SCHOOL_HOLY; sc <= SPELL_SCHOOL_ARCANE; ++sc)
            spCrit += (spCrit.empty() ? "" : "/") + f1(p->GetFloatValue(PLAYER_SPELL_CRIT_PERCENTAGE1 + sc));
        std::string st = "hp " + std::to_string(p->GetMaxHealth()) + " mana " + std::to_string(p->GetMaxPower(POWER_MANA)) +
            " ap " + std::to_string(int32(p->GetTotalAttackPowerValue(BASE_ATTACK))) +
            " rap " + std::to_string(int32(p->GetTotalAttackPowerValue(RANGED_ATTACK))) +
            " sp " + std::to_string(p->SpellBaseDamageBonusDone(SPELL_SCHOOL_MASK_ALL)) +
            " heal " + std::to_string(p->SpellBaseHealingBonusDone(SPELL_SCHOOL_MASK_ALL)) +
            " crit " + f1(p->GetFloatValue(PLAYER_CRIT_PERCENTAGE)) +
            // crit parts (Player::UpdateCritPercentage): rating points, flat (auras), pct (agility), weapon skill
            " [critR " + std::to_string(p->GetUInt32Value(PLAYER_FIELD_COMBAT_RATING_1 + CR_CRIT_MELEE)) +
            " flat " + f1(p->GetBaseModValue(CRIT_PERCENTAGE, FLAT_MOD)) + " agi% " + f1(p->GetBaseModValue(CRIT_PERCENTAGE, PCT_MOD)) +
            " wskill " + std::to_string(p->GetWeaponSkillValue(BASE_ATTACK)) + " str " + std::to_string(int32(p->GetStat(STAT_STRENGTH))) +
            " agi " + std::to_string(int32(p->GetStat(STAT_AGILITY))) + " sta " + std::to_string(int32(p->GetStat(STAT_STAMINA))) +
            " hitR " + std::to_string(p->GetUInt32Value(PLAYER_FIELD_COMBAT_RATING_1 + CR_HIT_MELEE)) +
            " expR " + std::to_string(p->GetUInt32Value(PLAYER_FIELD_COMBAT_RATING_1 + CR_EXPERTISE)) + "]" +
            " rcrit " + f1(p->GetFloatValue(PLAYER_RANGED_CRIT_PERCENTAGE)) +
            " spcrit(h/f/n/fr/s/a) " + spCrit +
            " hit " + f1(p->m_modMeleeHitChance + p->GetRatingBonusValue(CR_HIT_MELEE)) +
            " sphit " + f1(p->m_modSpellHitChance + p->GetRatingBonusValue(CR_HIT_SPELL)) +
            " exp " + f1(p->GetExpertiseDodgeOrParryReduction(BASE_ATTACK)) +
            " haste " + f1(p->GetRatingBonusValue(CR_HASTE_MELEE)) + "/" + f1(p->GetRatingBonusValue(CR_HASTE_SPELL)) +
            " arp " + f1(p->GetRatingBonusValue(CR_ARMOR_PENETRATION)) +
            " armor " + std::to_string(p->GetArmor()) +
            " resil " + std::to_string(p->GetUInt32Value(PLAYER_FIELD_COMBAT_RATING_1 + CR_CRIT_TAKEN_MELEE)) +
            " dodge " + f1(p->GetFloatValue(PLAYER_DODGE_PERCENTAGE)) + " parry " + f1(p->GetFloatValue(PLAYER_PARRY_PERCENTAGE)) +
            " block " + f1(p->GetFloatValue(PLAYER_BLOCK_PERCENTAGE)) + " bv " + std::to_string(p->GetShieldBlockValue()) +
            " def " + std::to_string(p->GetDefenseSkillValue()) +
            " mh " + f1(p->GetFloatValue(UNIT_FIELD_MINDAMAGE)) + "-" + f1(p->GetFloatValue(UNIT_FIELD_MAXDAMAGE)) +
            " oh " + f1(p->GetFloatValue(UNIT_FIELD_MINOFFHANDDAMAGE)) + "-" + f1(p->GetFloatValue(UNIT_FIELD_MAXOFFHANDDAMAGE)) +
            " ranged " + f1(p->GetFloatValue(UNIT_FIELD_MINRANGEDDAMAGE)) + "-" + f1(p->GetFloatValue(UNIT_FIELD_MAXRANGEDDAMAGE)) +
            " ilvl " + std::to_string(uint32(p->GetAverageItemLevel()));
        auto auraList = [](Unit* u)
        {
            std::string s;
            for (auto const& [id, app] : u->GetAppliedAuras())
            {
                Aura const* a = app->GetBase();
                s += " " + std::to_string(id);
                if (a->GetStackAmount() > 1)
                    s += "x" + std::to_string(a->GetStackAmount());
                if (a->GetDuration() > 0)
                    s += ":" + std::to_string(a->GetDuration() / 1000) + "s";
                if (a->IsPassive())
                    s += "p";
                if (a->GetCasterGUID() != u->GetGUID())
                    s += "@";
            }
            return s;
        };
        std::string who = LaneTag(l) + " " + std::string(side == 0 ? "A " : "B ") + p->GetName() + " (" +
                          std::to_string(p->GetGUID().GetCounter()) + ")";
        Say("debug stats " + who + ": " + st);
        std::string au = auraList(p);
        if (Pet* pet = p->GetPet())
            au += " | pet hp " + std::to_string(pet->GetMaxHealth()) + ":" + auraList(pet);
        Say("debug auras " + who + ":" + au);
        std::string gear;
        for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
            if (Item* it = p->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
            {
                // slot:item/permanent enchant/gems (socket 1-3, socket bonus, belt buckle)
                gear += " " + std::to_string(slot) + ":" + std::to_string(it->GetEntry()) + "/" +
                        std::to_string(it->GetEnchantmentId(PERM_ENCHANTMENT_SLOT)) + "/";
                for (uint8 e = SOCK_ENCHANTMENT_SLOT; e <= PRISMATIC_ENCHANTMENT_SLOT; ++e)
                    gear += (e == SOCK_ENCHANTMENT_SLOT ? "" : ",") + std::to_string(it->GetEnchantmentId(EnchantmentSlot(e)));
            }
        Say("debug gear " + who + ":" + gear);
    }

    // Stops the lane's duel, clears its hooks and logs its fighters out.
    // First-mover fairness (tuning agent 2026-11-16). Map::Update runs players in map-list order and a player joins the
    // list at its head (MapReference::insertFirst), so the fighter that logged in LAST acts first in every tick. At the
    // duel start that decides the opener (warrior mirror: the first Charge stun won 70%); the bench logs side A in before
    // side B, so B acted first in 73% of 2200 main-bench rounds and won 62%. Fix: a random side's AI is held from the
    // countdown until the first bench tick of the fight - the other side opens, chosen by a coin flip.
    void HoldRelease(Lane& L, uint32 l, bool mark)
    {
        if (L.holdGuid.IsEmpty())
            return;
        PlayerbotAI::SetAiPaused(L.holdGuid, false);
        if (mark)
            FightRecorder::Mark(l, "first_hold", std::string("\"side\":\"") + (L.holdGuid == L.guid[1] ? "B" : "A") + "\"");
        L.holdGuid.Clear();
    }

    void ReleaseLane(uint32 l)
    {
        Lane& L = g.lanes[l];
        HoldRelease(L, l, false);
        g_lanes[l].live = false;
        g_lanes[l].raw[0] = 0;
        g_lanes[l].raw[1] = 0;
        if (L.loggedOut)
            return;
        L.loggedOut = true;
        for (ObjectGuid const& gd : L.guid)
        {
            if (gd.IsEmpty())
                continue;
            if (Player* p = ObjectAccessor::FindConnectedPlayer(gd))
                if (p->duel)
                    p->DuelComplete(DUEL_INTERRUPTED);
            BotTactics::SetPvpOverride(gd, -1);
            PlayerbotAI::SetLegacyPvp(gd, false);
            Brain::SetOverride(gd, -1);
            sRandomPlayerbotMgr.LogoutPlayerBot(gd);
        }
    }

    // Ends one lane. reason is "done" or "aborted: ...". Never ends the run by itself.
    void EndLane(uint32 l, std::string const& reason)
    {
        Lane& L = g.lanes[l];
        if (L.claimed)
        {
            // Give the unfinished round back so another lane can run it.
            L.claimed = false;
            if (g.claimed)
                --g.claimed;
        }
        L.endReason = reason;
        PvpTelemetry::MatchDiscard(l);
        StopRecording(l, "abort", 0);
        L.st = St::Idle;
        L.stMs = 0;
        ReleaseLane(l);
        // Not "[Bench] done/aborted ...": bench_series.ps1 takes that prefix as the end of the run.
        Say(LaneTag(l) + " " + reason + " after " + std::to_string(L.done) + " rounds");
    }

    void Finish(std::string const& why)
    {
        std::ostringstream out;
        uint32 n = g.round ? g.round : 1;
        out << why << " | pvp mask " << g.pvpMask << " | " << g.spec[0].Label() << " vs " << g.spec[1].Label() << " | rounds " << g.round << " | wins A " << g.wins[0] << " B " << g.wins[1]
            << " draws " << g.draws << " nostart " << g.noStart << " fled A " << g.fled[0] << " B " << g.fled[1]
            << " | avg dur " << (g.sumDurMs / n / 1000.0)
            << "s | avg dmg A " << g.sumDmg[0] / n << " B " << g.sumDmg[1] / n << " | avg heal A " << g.sumHeal[0] / n
            << " B " << g.sumHeal[1] / n << " | interrupts A " << g.sumInt[0] << " B " << g.sumInt[1] << " | cc A "
            << g.sumCc[0] << " B " << g.sumCc[1] << " | trinket A " << g.sumTrinket[0] << " B " << g.sumTrinket[1]
            << " | csv " << g.csvPath;
        Say(out.str());
        if (g_bdOn.exchange(false))
        {
            std::lock_guard<std::mutex> lk(g_bdMx);
            for (int side = 0; side < 2; ++side)
                for (int kind = 0; kind < 2; ++kind)
                {
                    std::vector<std::pair<uint64, std::pair<uint32, uint32>>> rows;  // total, (spell, hits)
                    uint64 sum = 0;
                    for (auto const& [k, v] : g_bd)
                        if (k.side == side && k.kind == kind)
                        {
                            rows.push_back({v.first, {k.spell, v.second}});
                            sum += v.first;
                        }
                    std::sort(rows.begin(), rows.end(), [](auto const& a, auto const& b) { return a.first > b.first; });
                    std::ostringstream o;
                    o << "breakdown " << (side ? "B " : "A ") << g.spec[side].Label() << (kind ? " heal-in" : " dmg")
                      << " per round " << sum / n << ":";
                    for (size_t i = 0; i < rows.size() && i < 16; ++i)
                    {
                        uint32 id = rows[i].second.first;
                        std::string nm = id == 0 ? "melee" : id == BD_UNKNOWN ? "?" : "";
                        if (nm.empty())
                            if (SpellInfo const* si = sSpellMgr->GetSpellInfo(id))
                                nm = si->SpellName[0] ? si->SpellName[0] : "";
                        o << " " << nm << "(" << id << ") " << rows[i].first / n << " x" << rows[i].second.second / n << ";";
                    }
                    Say(o.str());
                }
            g_bd.clear();
        }
        if (g.csv.is_open())
        {
            g.csv << "# " << out.str() << "\n";
            g.csv.close();
        }
        PvpTelemetry::RunEnd(why);
        g_laneCount = 0;
        for (uint32 l = 0; l < g.laneCount; ++l)
        {
            ReleaseLane(l);
            g.lanes[l].st = St::Idle;
        }
        // rotating fighters that sat in the pool (not in a lane) at the end
        for (size_t i = 0; i < g.poolOrder.size(); ++i)
        {
            if (!g.poolFree[i])
                continue;
            ObjectGuid gd = g.poolOrder[i];
            g.poolFree[i] = false;
            if (Player* p = ObjectAccessor::FindConnectedPlayer(gd))
                if (p->duel)
                    p->DuelComplete(DUEL_INTERRUPTED);
            BotTactics::SetPvpOverride(gd, -1);
            PlayerbotAI::SetLegacyPvp(gd, false);
            Brain::SetOverride(gd, -1);
            sRandomPlayerbotMgr.LogoutPlayerBot(gd);
        }
        g.running = false;
    }

    // Ground check of one lane spot (centre cx, cy): every point of a disc of radius `radius` (8 yd grid) must have
    // terrain within `tol` yd of the centre, no object (rock, building) on it and no water, and the centre must be
    // within `zTol` of the configured bench z (a mesa top is flat too). Returns the ground z of the centre or
    // INVALID_HEIGHT, with the reason of a refusal in `why`.
    // v112: lanes 5-8 of the Shimmering Flats line (y -4370 .. -4670) lay under a mesa 100-190 yd higher; the
    // fighters were put at the fixed bench z (inside the terrain) and Shadowstep / Feral Charge snapped them onto the
    // mesa ("fled" in 151 of 309 rounds there, 11 of 306 on lanes 1-4).
    float LaneGround(Map* map, float cx, float cy, float radius, float tol, float zTol, std::string& why)
    {
        float zc = map->GetGridHeight(cx, cy);
        if (zc <= INVALID_HEIGHT)
        {
            why = "no terrain";
            return INVALID_HEIGHT;
        }
        if (std::fabs(zc - g.z) > zTol)
        {
            why = "ground z " + std::to_string(int(zc)) + " vs bench z " + std::to_string(int(g.z));
            return INVALID_HEIGHT;
        }
        for (float dx = -radius; dx <= radius + 0.01f; dx += 8.0f)
            for (float dy = -radius; dy <= radius + 0.01f; dy += 8.0f)
            {
                if (dx * dx + dy * dy > radius * radius + 0.01f)
                    continue;
                float x = cx + dx, y = cy + dy;
                float zt = map->GetGridHeight(x, y);
                if (zt <= INVALID_HEIGHT || std::fabs(zt - zc) > tol)
                {
                    why = "terrain " + std::to_string(int(zt)) + " at (" + std::to_string(int(x)) + "," + std::to_string(int(y)) + ")";
                    return INVALID_HEIGHT;
                }
                // highest floor up to 40 yd above the terrain: a rock / building / overhang shows up here
                float floor = map->GetHeight(PHASEMASK_NORMAL, x, y, zt + 40.0f, true, 80.0f);
                if (floor > zt + 2.0f)
                {
                    why = "object " + std::to_string(int(floor - zt)) + " yd high at (" + std::to_string(int(x)) + "," +
                          std::to_string(int(y)) + ")";
                    return INVALID_HEIGHT;
                }
                if (map->IsInWater(PHASEMASK_NORMAL, x, y, zt + 0.5f, DEFAULT_COLLISION_HEIGHT))
                {
                    why = "water at (" + std::to_string(int(x)) + "," + std::to_string(int(y)) + ")";
                    return INVALID_HEIGHT;
                }
            }
        return zc;
    }

    // Picks `lanes` lane centres on flat open ground: the configured line first (bench spot + i * LaneSpacing along Y,
    // so flat historic lanes keep their place), then the line the other way, then parallel lines |LaneSpacing| apart
    // along X. Sets L.x / L.y / L.z (real ground height). Returns false when not enough flat spots exist; then the
    // lanes keep the old fixed placement and `report` says so.
    bool PlaceLanes(uint32 lanes, std::string& report)
    {
        float radius = sConfigMgr->GetOption<float>("BotTactics.Bench.FlatRadius", 40.0f);
        float tol = sConfigMgr->GetOption<float>("BotTactics.Bench.FlatTolerance", 4.0f);
        float zTol = sConfigMgr->GetOption<float>("BotTactics.Bench.FlatZTolerance", 12.0f);
        float step = g.laneSpacing != 0.0f ? g.laneSpacing : 100.0f;
        float colStep = std::max(std::fabs(step), 2.0f * radius + 10.0f);
        Map* map = sMapMgr->CreateBaseMap(g.mapId);
        struct Cand { int col; int k; };
        std::vector<Cand> cands;
        for (int col : {0, 1, -1, 2, -2})
        {
            for (int k = 0; k < 16; ++k)
                cands.push_back({col, k});
            for (int k = -1; k > -16; --k)
                cands.push_back({col, k});
        }
        uint32 placed = 0;
        std::string skipped;
        for (Cand const& c : cands)
        {
            if (!map || placed >= lanes)
                break;
            float cx = g.x + float(c.col) * colStep, cy = g.y + float(c.k) * step;
            std::string why;
            float z = LaneGround(map, cx, cy, radius, tol, zTol, why);
            if (z <= INVALID_HEIGHT)
            {
                if (skipped.size() < 600)
                    skipped += " (" + std::to_string(int(cx)) + "," + std::to_string(int(cy)) + "): " + why + ";";
                continue;
            }
            Lane& L = g.lanes[placed++];
            L.x = cx;
            L.y = cy;
            L.z = z + 0.5f;
        }
        if (placed < lanes)
        {
            for (uint32 l = 0; l < lanes; ++l)
            {
                g.lanes[l].x = g.x;
                g.lanes[l].y = g.y + float(l) * g.laneSpacing;
                g.lanes[l].z = g.z;
            }
            report = "only " + std::to_string(placed) + " flat lane spot(s) for " + std::to_string(lanes) +
                     " lanes - old fixed placement used (UNCHECKED ground). Skipped:" + skipped;
            return false;
        }
        report = "lanes on flat ground:";
        for (uint32 l = 0; l < lanes; ++l)
            report += " " + std::to_string(l + 1) + "=(" + std::to_string(int(g.lanes[l].x)) + "," +
                      std::to_string(int(g.lanes[l].y)) + "," + std::to_string(int(g.lanes[l].z)) + ")";
        if (!skipped.empty())
            report += " | skipped:" + skipped;
        return true;
    }

    void ResetFighter(Player* p, float x, float y, float z, float o)
    {
        if (p->duel)
            p->DuelComplete(DUEL_INTERRUPTED);
        if (!p->IsAlive())
            p->ResurrectPlayer(1.0f);
        p->CombatStop(true);
        p->RemoveArenaAuras();
        p->RemoveAllSpellCooldown();
        Brain::ForgetSeen(p->GetGUID());  // Stage 3a: the seen-cast cooldown tracker resets with the real cooldowns
        p->SetFullHealth();
        p->SetPower(POWER_MANA, p->GetMaxPower(POWER_MANA));
        p->SetPower(POWER_ENERGY, p->GetMaxPower(POWER_ENERGY));
        p->SetPower(POWER_RAGE, 0);
        p->SetPower(POWER_RUNIC_POWER, 0);
        if (Pet* pet = p->GetPet())
            if (pet->IsAlive())
                pet->SetFullHealth();
        bool ok = p->TeleportTo(g.mapId, x, y, z, o);
        LOG_INFO("module", "[Bench] teleport {} map {} -> {} ({:.1f},{:.1f},{:.1f}): {}", p->GetName(), p->GetMapId(),
                 g.mapId, x, y, z, ok ? "ok" : "REFUSED");
    }

    // Diagnostic + safety net while waiting for fighters to arrive.
    void NudgeArrival(Player* p)
    {
        if (p->IsBeingTeleportedFar())
            p->GetSession()->HandleMoveWorldportAck();
        else if (p->IsBeingTeleportedNear())
            if (PlayerbotAI* ai = GET_PLAYERBOT_AI(p))
                ai->HandleTeleportAck();
    }

    void LogWhere(Player* p)
    {
        LOG_INFO("module", "[Bench] {}: inWorld={} map={} pos=({:.1f},{:.1f},{:.1f}) tpFar={} tpNear={} alive={}",
                 p->GetName(), p->IsInWorld(), p->GetMapId(), p->GetPositionX(), p->GetPositionY(), p->GetPositionZ(),
                 p->IsBeingTeleportedFar(), p->IsBeingTeleportedNear(), p->IsAlive());
    }

    // Hunter pet back every round. A pet that died or was dismissed in the last round stayed missing for the rest
    // of the run: the playerbots non-combat "call pet" / "revive pet" (10 s cast) do not fit in the 8 s settle,
    // and the duel starts in combat mode. Triggered casts: no cast time, no reagents, no cooldown.
    // Returns true when a pet is out and alive.
    bool PetReady(Player* p)
    {
        if (p->getClass() != CLASS_HUNTER)
            return true;
        Pet* pet = p->GetPet();
        return pet && pet->IsAlive() && pet->IsInWorld();
    }

    bool RestorePet(Player* p)
    {
        if (p->getClass() != CLASS_HUNTER)
            return true;
        Pet* pet = p->GetPet();
        if (pet && pet->IsAlive())
        {
            pet->SetFullHealth();
            pet->SetPower(POWER_FOCUS, pet->GetMaxPower(POWER_FOCUS));
            return true;
        }
        constexpr uint32 SPELL_CALL_PET = 883, SPELL_REVIVE_PET = 982;
        if (!pet && p->CastSpell(p, SPELL_CALL_PET, true) == SPELL_CAST_OK)
            return false; // summoned next tick
        p->CastSpell(p, SPELL_REVIVE_PET, true);
        return false;
    }

    void TopUp(Player* p)
    {
        p->SetFullHealth();
        p->SetPower(POWER_MANA, p->GetMaxPower(POWER_MANA));
        p->SetPower(POWER_ENERGY, p->GetMaxPower(POWER_ENERGY));
        p->RemoveAllSpellCooldown();
        Brain::ForgetSeen(p->GetGUID());  // Stage 3a: the seen-cast cooldown tracker resets with the real cooldowns
        // bots mount up while they wait (one warrior rode a Great Blue Elekk into a round)
        if (p->IsMounted())
        {
            p->Dismount();
            p->RemoveAurasByType(SPELL_AURA_MOUNTED);
        }
    }

    void StartRecording(uint32 l, Player* a, Player* b)
    {
        Lane& L = g.lanes[l];
        L.recording = false;
        if (!FightRecorder::Enabled())
            return;
        std::vector<FightRecorder::UnitDesc> units;
        for (int s = 0; s < 2; ++s)
            units.push_back({L.guid[s], std::string(s == 0 ? "A" : "B") + "1",
                             g.spec[s].name + ":" + std::to_string(g.spec[s].tab), g.spec[s].cls, g.spec[s].tab,
                             s == 0 ? 'A' : 'B'});
        char stamp[32];
        std::time_t now = std::time(nullptr);
        std::strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", std::localtime(&now));
        std::string id = "duel_" + g.spec[0].FileTag() + "_vs_" + g.spec[1].FileTag() + "_m" + std::to_string(g.pvpMask) +
                         "_" + stamp + "_r" + std::to_string(g.claimed) + "_L" + std::to_string(l + 1);
        // centre = duel flag (midpoint of the challenge spots): the duel area is 40 / 50 yd around it
        std::string extra = "\"kind\":\"duel\",\"pvpMask\":" + std::to_string(g.pvpMask) +
                            ",\"startGap\":" + std::to_string(g.startGap);
        L.recording = !FightRecorder::MatchStart(l, id, units, a->GetMap(), "duel", L.x, L.y, L.z, extra).empty();
    }

    void StopRecording(uint32 l, std::string const& result, uint64 durMs)
    {
        Lane& L = g.lanes[l];
        if (!L.recording)
            return;
        L.recording = false;
        if (result == "abort")
            FightRecorder::Discard(l);
        else
            FightRecorder::MatchEnd(l, result, durMs);
    }

    void Record(uint32 l, char const* result, uint32 durMs, Player* a, Player* b)
    {
        Lane& L = g.lanes[l];
        LaneShared& sh = g_lanes[l];
        float hp[2] = {a ? a->GetHealthPct() : 0.f, b ? b->GetHealthPct() : 0.f};
        g.csv << (g.round + 1) << "," << (l + 1) << "," << g.spec[0].Label() << ","
              << g.spec[1].Label() << "," << result << "," << sh.endType.load() << ","
              << durMs;
        for (int s = 0; s < 2; ++s)
        {
            g.csv << "," << sh.stats[s].dmg.load() << "," << sh.stats[s].heal.load() << "," << sh.stats[s].casts.load()
                  << "," << sh.stats[s].interrupts.load() << "," << sh.stats[s].cc.load() << ","
                  << sh.stats[s].trinket.load() << "," << uint32(hp[s]);
            g.sumDmg[s] += sh.stats[s].dmg.load();
            g.sumHeal[s] += sh.stats[s].heal.load();
            g.sumInt[s] += sh.stats[s].interrupts.load();
            g.sumCc[s] += sh.stats[s].cc.load();
            g.sumTrinket[s] += sh.stats[s].trinket.load();
        }
        g.csv << "\n";
        g.csv.flush();
        g.sumDurMs += durMs;
        ++g.round;
        ++L.done;
        L.claimed = false;
        Say("round " + std::to_string(g.round) + "/" + std::to_string(g.rounds) + " (" + LaneTag(l) + "): " + result +
            " in " + std::to_string(durMs / 1000) + "s" +
            (g.rotate ? " [A " + std::to_string(L.guid[0].GetCounter()) + " vs B " + std::to_string(L.guid[1].GetCounter()) + "]" : ""));
        ReturnToPool(l);
    }

    // One lane's state machine. prepBudget: only one lane runs the (heavy) Prep per world tick.
    void TickLane(uint32 l, uint32 diff, bool& prepBudget)
    {
        Lane& L = g.lanes[l];
        LaneShared& sh = g_lanes[l];
        if (L.st == St::Idle)
            return;
        L.stMs += diff;

        Player* a = ObjectAccessor::FindConnectedPlayer(L.guid[0]);
        Player* b = ObjectAccessor::FindConnectedPlayer(L.guid[1]);

        bool slotOpen = L.guid[0].IsEmpty() || L.guid[1].IsEmpty(); // rotation: between rounds, fighter(s) in the pool
        if (L.st != St::LoggingIn && !(L.st == St::Setup && slotOpen) && (!a || !b))
        {
            EndLane(l, "aborted: a fighter went offline");
            return;
        }

        bool swap = (L.done % 2) == 1;
        switch (L.st)
        {
            case St::LoggingIn:
            {
                bool ready = a && b && a->IsInWorld() && b->IsInWorld() && GET_PLAYERBOT_AI(a) && GET_PLAYERBOT_AI(b);
                if (ready)
                {
                    L.st = St::Prep;
                    L.stMs = 0;
                    break;
                }
                L.loginRearmMs += diff;
                if (L.loginRearmMs >= 5000)
                {
                    L.loginRearmMs = 0;
                    for (ObjectGuid const& gd : L.guid)
                        if (!ObjectAccessor::FindConnectedPlayer(gd))
                            sRandomPlayerbotMgr.AddPlayerBot(gd, 0);
                }
                if (L.stMs > 120000)
                    EndLane(l, "aborted: fighters did not log in");
                break;
            }
            case St::Prep:
            {
                if (!prepBudget)
                    break;
                prepBudget = false;
                Player* f[2] = {a, b};
                for (int s = 0; s < 2; ++s)
                {
                    PvpLoadout::Pin(f[s]->GetGUID());  // bench premade on talent group 0: no loadout switching
                    PlayerbotFactory factory(f[s], 80, ITEM_QUALITY_EPIC, 0);
                    factory.Randomize(false);
                    PlayerbotFactory::InitTalentsBySpecNo(f[s], g.spec[s].premade, true);
                    // Randomize glyphed the random talents it rolled: the premade's own glyphs.
                    factory.InitGlyphs(false, g.spec[s].premade);
                    if (PlayerbotAI* ai = GET_PLAYERBOT_AI(f[s]))
                        ai->ResetStrategies(false);
                    BotTactics::ClearBenchBags(f[s]);  // v114: a unique bag copy blocked EquipSeason's medallion
                    bool geared = ArenaRosterGear::EquipSeason(f[s], g.spec[s].tab, ArenaSeason(g.season));
                    Say(LaneTag(l) + ": " + std::string(f[s]->GetName()) + ": " +
                        BotTactics::PinBenchGear(f[s], g.spec[s].Label() + "/" + std::to_string(g.spec[s].premade) + "/s" +
                                                           std::to_string(g.season)));
                    Say(LaneTag(l) + ": " + std::string(f[s]->GetName()) + ": " + BotTactics::NormalizeBenchFighter(f[s]));
                    Say(LaneTag(l) + ": " + std::string(f[s]->GetName()) + " (" + g.spec[s].Label() + ", premade " +
                        std::to_string(g.spec[s].premade) + " '" + BotTacticsPremade::Name(g.spec[s].cls, g.spec[s].premade) +
                        "') talents " + PvpLoadout::PointsText(f[s]) + " glyphs [" + PvpLoadout::GlyphText(f[s]) + "] level " +
                        std::to_string(f[s]->GetLevel()) + ", ilvl " +
                        std::to_string(uint32(f[s]->GetAverageItemLevel())) + (geared ? "" : " (season set incomplete)"));
                }
                L.st = St::Setup;
                L.stMs = 0;
                break;
            }
            case St::Setup:
            {
                if (!L.claimed)
                {
                    if (g.claimed >= g.rounds)
                    {
                        // All rounds are taken. Wait while another lane still runs one (it may abort and
                        // give it back), finish once none does.
                        bool othersBusy = false;
                        for (uint32 o = 0; o < g.laneCount; ++o)
                            if (o != l && g.lanes[o].claimed)
                                othersBusy = true;
                        if (!othersBusy)
                            EndLane(l, "done");
                        break;
                    }
                    ++g.claimed;
                    L.claimed = true;
                }
                if (slotOpen)
                {
                    // strict rotation first; after 30 s (preferred fighter held by an aborted lane) any free one
                    if (!FillFromPool(l, L.stMs < 30000))
                        break; // not free yet: try next tick (round stays claimed)
                    a = ObjectAccessor::FindConnectedPlayer(L.guid[0]);
                    b = ObjectAccessor::FindConnectedPlayer(L.guid[1]);
                    if (!a || !b)
                    {
                        EndLane(l, "aborted: a pool fighter is offline");
                        break;
                    }
                }
                sh.ResetRound();
                HoldRelease(L, l, false);
                L.spread = false;
                L.dbgLogged = false;
                L.places = 0;
                // Alternate sides and challenger every round so neither fighter keeps a positional edge.
                // Duels: challenge from g.gap (<= 10 yd duel request range), spread to startGap in the countdown.
                // World fights (mask 1024) need no request: start at startGap right away.
                float gap = (g.pvpMask > 0 && (g.pvpMask & 1024) && g.startGap > 0.0f) ? g.startGap : g.gap;
                L.sx[0] = swap ? L.x + gap / 2 : L.x - gap / 2;
                L.sx[1] = swap ? L.x - gap / 2 : L.x + gap / 2;
                L.misplaced = 0;
                ResetFighter(a, L.sx[0], L.y, L.z, swap ? 3.14159265f : 0.0f);
                ResetFighter(b, L.sx[1], L.y, L.z, swap ? 0.0f : 3.14159265f);
                L.st = St::Settle;
                L.stMs = 0;
                break;
            }
            case St::Settle:
            {
                if (L.stMs < 8000)
                    break;
                if (!a->IsInWorld() || !b->IsInWorld() || a->GetMapId() != g.mapId || b->GetMapId() != g.mapId ||
                    a->IsBeingTeleported() || b->IsBeingTeleported())
                {
                    if (L.stMs >= 12000)
                    {
                        NudgeArrival(a);
                        NudgeArrival(b);
                    }
                    if (L.stMs / 5000 != (L.stMs - diff) / 5000)
                    {
                        LogWhere(a);
                        LogWhere(b);
                    }
                    if (L.stMs > 40000)
                        EndLane(l, "aborted: fighters did not arrive at the bench spot");
                    break;
                }
                if (!a->IsAlive() || !b->IsAlive())
                {
                    L.st = St::Setup;
                    break;
                }
                // Where they actually landed (a height probe passed lane 2: ground found at 103 under the
                // spot) yet one fighter always ended at z 70 - 33 yd below the other, out of duel request range.
                if ((std::fabs(a->GetPositionZ() - b->GetPositionZ()) > 4.0f || std::fabs(a->GetPositionZ() - L.z) > 6.0f ||
                     std::fabs(b->GetPositionZ() - L.z) > 6.0f) &&
                    L.spotMoves < 6)
                {
                    ++L.spotMoves;
                    float from = L.y;
                    L.y += 5.0f;
                    Say(LaneTag(l) + ": fighters landed on different levels (z " + std::to_string(int(a->GetPositionZ())) +
                        " / " + std::to_string(int(b->GetPositionZ())) + ", lane z " + std::to_string(int(L.z)) +
                        ") at y " + std::to_string(int(from)) + " - lane moved to y " + std::to_string(int(L.y)));
                    L.st = St::Setup; // teleport again (round stays claimed)
                    L.stMs = 0;
                    break;
                }
                // v111: both fighters at their start spot (bench v106 m1152: a paladin started at (-6000,-4250), 40 yd off
                // its spot and 39.5 yd from the hunter, fought a mob there and the round timed out at 150 s). Teleport the
                // stray one again (up to 3 times, then the round goes on with a log line).
                if (L.misplaced < 3)
                {
                    bool off = false;
                    for (int s = 0; s < 2; ++s)
                    {
                        Player* p = s == 0 ? a : b;
                        if (p->GetDistance2d(L.sx[s], L.y) > 5.0f)
                        {
                            Say(LaneTag(l) + ": " + p->GetName() + " not at its start spot (" + std::to_string(int(p->GetPositionX())) +
                                "," + std::to_string(int(p->GetPositionY())) + ", spot " + std::to_string(int(L.sx[s])) + "," +
                                std::to_string(int(L.y)) + ") - teleport again");
                            p->CombatStop(true);
                            if (p->IsMounted())
                                p->RemoveAurasByType(SPELL_AURA_MOUNTED);
                            p->TeleportTo(g.mapId, L.sx[s], L.y, L.z, p->GetOrientation());
                            off = true;
                        }
                    }
                    if (off)
                    {
                        ++L.misplaced;
                        L.stMs = 4000;  // settle again (the 8 s wait restarts at 4 s)
                        break;
                    }
                }
                // hunter pet out and alive before the round (tries once a second, gives up after 16 s)
                if (!PetReady(a) || !PetReady(b))
                {
                    if (L.stMs < 16000)
                    {
                        if (L.stMs / 1000 != (L.stMs - diff) / 1000)
                        {
                            RestorePet(a);
                            RestorePet(b);
                        }
                        break;
                    }
                    Say(LaneTag(l) + ": hunter pet still missing after 16 s (" + std::string(PetReady(a) ? "" : a->GetName()) +
                        " " + std::string(PetReady(b) ? "" : b->GetName()) + ")");
                }
                RestorePet(a);
                RestorePet(b);
                TopUp(a);
                TopUp(b);
                // the opponent is known here: warlock pet by matchup (Succubus vs a melee, Felhunter otherwise)
                Brain::PrepMatchupPet(a, b);
                Brain::PrepMatchupPet(b, a);
                if (!L.dbgLogged)
                {
                    DebugFighterStats(l, a, 0);
                    DebugFighterStats(l, b, 1);
                    L.dbgLogged = g.debugStats;
                }
                // mask 1024 = open-world fight instead of a duel: both FFA-flagged, each attacks the other, the
                // round ends with a death (tests the Brain.WorldPvp path: no duel, no arena)
                if (g.pvpMask > 0 && (g.pvpMask & 1024))
                {
                    for (Player* p : {a, b})
                        SetWorldFfa(p, true);
                    a->SetSelection(b->GetGUID());
                    b->SetSelection(a->GetGUID());
                    // v98: mask 128 = both start on a ground mount, out of combat (world PvP opener test: the bots
                    // must open with a spell through auto dismount, no stop-dismount-wait pause). No forced Attack
                    // then - the bots' own AI opens.
                    if (g.pvpMask & 128)
                    {
                        for (Player* p : {a, b})
                            p->CastSpell(p, 458 /*Brown Horse*/, true);
                        LOG_INFO("module", "[Bench] {}: mounted start A {} B {}", LaneTag(l), a->IsMounted() ? 1 : 0,
                                 b->IsMounted() ? 1 : 0);
                    }
                    else
                    {
                        a->Attack(b, true);
                        b->Attack(a, true);
                    }
                    sh.ResetRound();
                    sh.stats[0].Reset();
                    sh.stats[1].Reset();
                    sh.liveSinceMs = getMSTime();
                    sh.live = true;
                    PvpTelemetry::MatchStart(l, {{L.guid[0], g.spec[0].Label(), 'A'}, {L.guid[1], g.spec[1].Label(), 'B'}});
                    StartRecording(l, a, b);
                    L.tries = 0;
                    L.st = St::Fight;
                    L.stMs = 0;
                    break;
                }
                // v97: the fighters can walk off during the settle (v95 lane 4: 58 yd apart at the request, duel cast
                // failed, no flag). Place both at their lane start right before every request, check they stand within
                // 10 yd of each other 0.6 s later, place once more if not; still apart = back to Setup.
                if (L.places == 0 || (L.places == 1 && L.stMs - L.placeMs >= 600 && a->GetExactDist2d(b) >= 10.0f))
                {
                    if (L.places == 1)
                        LOG_INFO("module", "[Bench] {}: fighters {:.1f} yd apart after placement - placing again",
                                 LaneTag(l), a->GetExactDist2d(b));
                    for (Player* p : {a, b})
                    {
                        bool left = (p == a) != swap;
                        float x = L.x + (left ? -g.gap / 2 : g.gap / 2), y = L.y, z = L.z + 2.0f;
                        p->UpdateGroundPositionZ(x, y, z);
                        p->StopMoving();
                        p->GetMotionMaster()->Clear();
                        p->AttackStop();
                        p->NearTeleportTo(x, y, z, left ? 0.0f : 3.14159265f, false, false, true /*withPet*/);
                    }
                    ++L.places;
                    L.placeMs = L.stMs;
                    break;
                }
                if (L.stMs - L.placeMs < 600)
                {
                    NudgeArrival(a);
                    NudgeArrival(b);
                    break;
                }
                if (a->GetExactDist2d(b) >= 10.0f)
                {
                    Say(LaneTag(l) + ": fighters " + std::to_string(int(a->GetExactDist2d(b))) +
                        " yd apart after 2 placements - round set up again");
                    L.st = St::Setup; // same claimed round
                    L.stMs = 0;
                    if (++L.tries < 3)
                        break;
                    L.tries = 0;
                    ++g.noStart;
                    Record(l, "nostart", 0, a, b);
                    break;
                }
                {
                    Player* challenger = swap ? b : a;
                    Player* challenged = challenger == a ? b : a;
                    SpellCastResult res = challenger->CastSpell(challenged, SPELL_DUEL, true);
                    if (res != SPELL_CAST_OK)
                        LOG_INFO("module", "[Bench] {}: duel cast failed: SpellCastResult {} (area {})", LaneTag(l),
                                 uint32(res), challenger->GetAreaId());
                    else if (!challenged->duel || !challenger->duel)
                        // Spell::EffectDuel returns silently when either side still has a duel object or no social
                        LOG_INFO("module", "[Bench] {}: duel cast ok but no duel: challenger {} duel={} (opp {}, state {}), "
                                 "challenged {} duel={} (opp {}, state {}) social={} combat {}/{} area {}/{}",
                                 LaneTag(l), challenger->GetName(), challenger->duel ? 1 : 0,
                                 challenger->duel && challenger->duel->Opponent ? challenger->duel->Opponent->GetName() : "-",
                                 challenger->duel ? int(challenger->duel->State) : -1, challenged->GetName(),
                                 challenged->duel ? 1 : 0,
                                 challenged->duel && challenged->duel->Opponent ? challenged->duel->Opponent->GetName() : "-",
                                 challenged->duel ? int(challenged->duel->State) : -1, challenged->GetSocial() ? 1 : 0,
                                 challenger->IsInCombat() ? 1 : 0, challenged->IsInCombat() ? 1 : 0,
                                 challenger->GetAreaId(), challenged->GetAreaId());
                }
                ++L.tries;
                L.st = St::Challenge;
                L.stMs = 0;
                break;
            }
            case St::Challenge:
            {
                if (sh.duelStarted)
                {
                    sh.stats[0].Reset();
                    sh.stats[1].Reset();
                    sh.liveSinceMs = getMSTime();
                    sh.live = true;
                    PvpTelemetry::MatchStart(
                        l, {{L.guid[0], g.spec[0].Label(), 'A'},
                            {L.guid[1], g.spec[1].Label(), 'B'}});
                    if (!L.recording)
                        StartRecording(l, a, b);
                    FightRecorder::Mark(l, "duel_start");
                    for (Player* p : {a, b})
                        if (p->IsMounted())
                        {
                            LOG_INFO("module", "[Bench] {}: {} mounted at duel start - dismounted", LaneTag(l), p->GetName());
                            p->Dismount();
                            p->RemoveAurasByType(SPELL_AURA_MOUNTED);
                        }
                    L.tries = 0;
                    L.st = St::Fight;
                    L.stMs = 0;
                    break;
                }
                Player* challenged = swap ? a : b;
                // Countdown running (3 s, nobody can attack yet): move both apart to startGap along the lane axis,
                // the duel flag stays at the midpoint (duel area: out of bounds beyond 50 yd, back in within 40).
                // Recording starts here so the replay shows the opening from the real start positions.
                if (!L.spread && challenged->duel && challenged->duel->State == DUEL_STATE_COUNTDOWN)
                {
                    L.spread = true;
                    for (Player* p : {a, b})
                    {
                        // a mount cast started in the settle would finish in the countdown (v90 timeouts: both mounted)
                        p->InterruptNonMeleeSpells(false);
                        if (p->IsMounted())
                        {
                            p->Dismount();
                            p->RemoveAurasByType(SPELL_AURA_MOUNTED);
                        }
                    }
                    if (g.startGap > g.gap)
                    {
                        for (Player* p : {a, b})
                        {
                            float sign = p->GetPositionX() < L.x ? -1.0f : 1.0f;
                            float x = L.x + sign * g.startGap / 2, y = L.y, z = L.z + 2.0f;
                            p->UpdateGroundPositionZ(x, y, z);
                            p->NearTeleportTo(x, y, z, sign < 0 ? 0.0f : 3.14159265f, false, false, true /*withPet*/);
                        }
                    }
                    StartRecording(l, a, b);
                    if (GameObject* flag = a->GetMap()->GetGameObject(a->GetGuidValue(PLAYER_DUEL_ARBITER)))
                        FightRecorder::Mark(l, "duel_flag", "\"x\":" + std::to_string(flag->GetPositionX()) + ",\"y\":" +
                                                                std::to_string(flag->GetPositionY()));
                }
                if (L.spread)
                {
                    NudgeArrival(a);
                    NudgeArrival(b);
                    // first-mover fairness (see HoldRelease): hold a random side for the whole countdown (from 2.5 s
                    // before its end it held in only 55 of 128 rounds - the countdown is often seen late)
                    if (L.holdGuid.IsEmpty())
                    {
                        L.holdGuid = L.guid[urand(0, 1)];
                        PlayerbotAI::SetAiPaused(L.holdGuid, true);
                    }
                }
                // Accept on the challenged side's behalf (same packet AcceptDuelAction sends) instead of
                // relying on the bot AI noticing the request: masterless bench bots do not always run "duel".
                if (L.stMs >= 1500 && challenged->duel && challenged->duel->State == DUEL_STATE_CHALLENGED)
                {
                    ObjectGuid flag = challenged->GetGuidValue(PLAYER_DUEL_ARBITER);
                    if (!flag.IsEmpty())
                    {
                        WorldPacket packet(CMSG_DUEL_ACCEPTED, 8);
                        packet << flag;
                        challenged->GetSession()->HandleDuelAcceptedOpcode(packet);
                        LOG_INFO("module", "[Bench] {}: duel accepted for {}", LaneTag(l), challenged->GetName());
                    }
                }
                if (L.stMs >= 3000 && (L.stMs - diff) < 3000 && !L.spread)
                {
                    // no countdown 3 s after the request: say why (lane 2 never started a duel in v88-v90)
                    Player* challenger = challenged == a ? b : a;
                    ObjectGuid fg = challenged->GetGuidValue(PLAYER_DUEL_ARBITER);
                    GameObject* go = fg.IsEmpty() ? nullptr : challenged->GetMap()->GetGameObject(fg);
                    LOG_INFO("module", "[Bench] {}: no countdown after 3 s: challenger {} duel={} state {} | challenged {} duel={} "
                             "state {} opp {} | arbiter {} go={} | pos A ({:.1f},{:.1f},{:.1f}) B ({:.1f},{:.1f},{:.1f}) area {}/{} zone {}",
                             LaneTag(l), challenger->GetName(), challenger->duel ? 1 : 0,
                             challenger->duel ? int(challenger->duel->State) : -1, challenged->GetName(),
                             challenged->duel ? 1 : 0, challenged->duel ? int(challenged->duel->State) : -1,
                             challenged->duel && challenged->duel->Opponent ? challenged->duel->Opponent->GetName() : "-",
                             fg.ToString(), go ? 1 : 0, a->GetPositionX(), a->GetPositionY(), a->GetPositionZ(),
                             b->GetPositionX(), b->GetPositionY(), b->GetPositionZ(), a->GetAreaId(), b->GetAreaId(),
                             a->GetZoneId());
                    // the check in Settle sees the teleport height; the drop shows only here (z 70 vs 103 on lane 2)
                    if (std::fabs(a->GetPositionZ() - b->GetPositionZ()) > 4.0f && L.spotMoves < 6)
                    {
                        ++L.spotMoves;
                        float from = L.y;
                        L.y += 5.0f;
                        Say(LaneTag(l) + ": fighters on different levels (z " + std::to_string(int(a->GetPositionZ())) + " / " +
                            std::to_string(int(b->GetPositionZ())) + ") at y " + std::to_string(int(from)) +
                            ", no duel possible - lane moved to y " + std::to_string(int(L.y)));
                        if (a->duel)
                            a->DuelComplete(DUEL_INTERRUPTED);
                        StopRecording(l, "abort", 0);
                        L.st = St::Setup; // same claimed round, not counted as a try
                        L.stMs = 0;
                        if (L.tries)
                            --L.tries;
                        break;
                    }
                }
                if (L.stMs > 20000)
                {
                    if (a->duel)
                        a->DuelComplete(DUEL_INTERRUPTED);
                    StopRecording(l, "abort", 0);
                    L.st = St::Setup;
                    L.stMs = 0;
                    if (L.tries < 3)
                        break; // retry the same (still claimed) round
                    L.tries = 0;
                    ++g.noStart;
                    Record(l, "nostart", 0, a, b);
                }
                break;
            }
            case St::Fight:
            {
                HoldRelease(L, l, true);  // first-mover fairness: the held side acts from this tick on
                bool worldFight = g.pvpMask > 0 && (g.pvpMask & 1024);
                bool ended = worldFight ? (!a->IsAlive() || !b->IsAlive()) : sh.duelEnded.load();
                bool timeout = !ended && L.stMs > g.timeoutMs;
                // v102/v103: the core strips the FFA flag on a zone / area update outside an FFA area
                // (Player::UpdateFFAPvPState: the area update right after the start teleport, and every crossing of
                // an area border while kiting) - then the fighters stop seeing each other as enemies (job 6 round 25
                // timed out with no fight). Re-assert it every tick from the round start, a cheap flag check.
                if (worldFight && !ended && !timeout)
                    for (Player* p : {a, b})
                        if (bool const lost = !p->IsFFAPvP(); SetWorldFfa(p, true) && lost)  // pets too
                        {
                            LOG_INFO("module", "[Bench] {}: FFA flag lost on {} at {} ms - re-set", LaneTag(l),
                                     p->GetName(), L.stMs);
                        }
                if (worldFight && L.stMs <= diff)
                {
                    L.leashMs = 0;
                    L.invalidLogged = false;
                }
                // mv13: a kiting fight drifted 80-225 yd off the lane (Prot vs Frost mage world) and both fighters
                // turned "invalid target" for each other -> 150 s timeout. Diagnostics once per round at the moment it
                // happens (area / zone / FFA / sanctuary state, and the playerbots Playerbots.PvpProhibitedZoneIds / AreaIds: the
                // bots drop an enemy player there as "invalid target" although the core still allows the attack), then the
                // leash below.
                if (worldFight && !ended && !timeout && !L.invalidLogged && a->IsAlive() && b->IsAlive() &&
                    (!a->IsValidAttackTarget(b) || !b->IsValidAttackTarget(a) ||
                     sPlayerbotAIConfig.IsPvpProhibited(a->GetZoneId(), a->GetAreaId()) ||
                     sPlayerbotAIConfig.IsPvpProhibited(b->GetZoneId(), b->GetAreaId())))
                {
                    L.invalidLogged = true;
                    for (Player* p : {a, b})
                    {
                        Player* o = p == a ? b : a;
                        AreaTableEntry const* area = sAreaTableStore.LookupEntry(p->GetAreaId());
                        LOG_INFO("module", "[Bench] {}: {} -> {} not a valid attack target at {} ms: pos ({:.0f},{:.0f}) "
                                 "{:.0f} yd off lane, zone {} area {} areaFlags 0x{:X}, ffa {} pvp {} sanctuary {} noPvpArea {} "
                                 "ffaArea {} hostile {} validTarget {} botPvpProhibited {} inCombat {}",
                                 LaneTag(l), p->GetName(), o->GetName(), L.stMs, p->GetPositionX(), p->GetPositionY(),
                                 p->GetDistance2d(L.x, L.y), p->GetZoneId(), p->GetAreaId(), area ? area->flags : 0,
                                 p->IsFFAPvP() ? 1 : 0, p->IsPvP() ? 1 : 0, p->IsInSanctuary() ? 1 : 0,
                                 p->pvpInfo.IsInNoPvPArea ? 1 : 0, p->pvpInfo.IsInFFAPvPArea ? 1 : 0,
                                 p->IsHostileTo(o) ? 1 : 0, p->IsValidAttackTarget(o) ? 1 : 0,
                                 sPlayerbotAIConfig.IsPvpProhibited(p->GetZoneId(), p->GetAreaId()) ? 1 : 0, p->IsInCombat() ? 1 : 0);
                    }
                }
                // world-round leash: either fighter > BotTactics.Bench.WorldLeash (60) yd from its start spot -> both back to their spots (HP, mana,
                // auras kept), still on each other. Not a flee: the bench must stay inside one valid FFA area.
                if (worldFight && !ended && !timeout && a->IsAlive() && b->IsAlive() && L.stMs - L.leashMs > 3000 &&
                    g.worldLeash > 0.0f &&
                    (a->GetDistance2d(L.sx[0], L.y) > g.worldLeash || b->GetDistance2d(L.sx[1], L.y) > g.worldLeash))
                {
                    LOG_INFO("module", "[Bench] {}: world leash at {} ms - {} {:.0f} yd / {} {:.0f} yd off their spots, "
                             "both back", LaneTag(l), L.stMs, a->GetName(), a->GetDistance2d(L.sx[0], L.y), b->GetName(),
                             b->GetDistance2d(L.sx[1], L.y));
                    L.leashMs = L.stMs;
                    for (int s = 0; s < 2; ++s)
                    {
                        Player* p = s == 0 ? a : b;
                        float x = L.sx[s], y = L.y, z = L.z + 2.0f;
                        p->UpdateGroundPositionZ(x, y, z);
                        p->StopMoving();
                        p->GetMotionMaster()->Clear();
                        p->NearTeleportTo(x, y, z, s == 0 ? 0.0f : 3.14159265f, false, false, true /*withPet*/);
                    }
                    for (Player* p : {a, b})
                        SetWorldFfa(p, true);
                    a->Attack(b, true);
                    b->Attack(a, true);
                }
                if (worldFight && !ended && !timeout && L.stMs > ((g.pvpMask & 128) ? 10000u : 3000u) &&
                    L.stMs % 3000 < diff)
                {
                    // keep them on each other (a bot that dropped the fight is pushed back into it)
                    if (!a->IsInCombat() && b->IsAlive())
                        a->Attack(b, true);
                    if (!b->IsInCombat() && a->IsAlive())
                        b->Attack(a, true);
                }
                if (!ended && !timeout)
                    break;
                sh.live = false;
                uint32 dur = L.stMs;
                char const* result = "draw";
                if (worldFight)
                {
                    for (Player* p : {a, b})
                    {
                        SetWorldFfa(p, false);
                        p->AttackStop();
                        p->CombatStop(true);
                    }
                    if (timeout)
                    {
                        ++g.draws;
                        result = "timeout";
                    }
                    else if (a->IsAlive() && !b->IsAlive())
                    {
                        ++g.wins[0];
                        result = "A";
                    }
                    else if (b->IsAlive() && !a->IsAlive())
                    {
                        ++g.wins[1];
                        result = "B";
                    }
                    else
                        ++g.draws;
                }
                else if (timeout)
                {
                    if (a->duel)
                        a->DuelComplete(DUEL_INTERRUPTED);
                    ++g.draws;
                    result = "timeout";
                }
                else if (sh.endType.load() == int(DUEL_FLED))
                {
                    // the loser left the duel area (> 50 yd from the flag for 10 s): its own result, not a win
                    uint64 w = sh.winnerRaw.load();
                    if (w == L.guid[0].GetRawValue())
                    {
                        ++g.fled[1];
                        result = "B_fled";
                    }
                    else if (w == L.guid[1].GetRawValue())
                    {
                        ++g.fled[0];
                        result = "A_fled";
                    }
                    else
                        ++g.draws;
                }
                else if (sh.endType.load() == int(DUEL_WON))
                {
                    uint64 w = sh.winnerRaw.load();
                    if (w == L.guid[0].GetRawValue())
                    {
                        ++g.wins[0];
                        result = "A";
                    }
                    else if (w == L.guid[1].GetRawValue())
                    {
                        ++g.wins[1];
                        result = "B";
                    }
                    else
                        ++g.draws;
                }
                else
                    ++g.draws;
                PvpTelemetry::MatchEnd(l, g.round + 1, result);
                StopRecording(l, result, dur);
                Record(l, result, dur, a, b);
                L.st = St::Setup; // claims the next round or ends the lane
                L.stMs = 0;
                break;
            }
            case St::Idle:
                break;
        }
    }

    void Tick(uint32 diff)
    {
        if (!g.running)
            return;
        bool prepBudget = true;
        for (uint32 l = 0; l < g.laneCount; ++l)
            TickLane(l, diff, prepBudget);

        bool anyActive = false;
        bool anyDone = false;
        std::string lastAbort;
        for (uint32 l = 0; l < g.laneCount; ++l)
        {
            Lane const& L = g.lanes[l];
            if (L.st != St::Idle)
                anyActive = true;
            else if (L.endReason == "done")
                anyDone = true;
            else if (!L.endReason.empty())
                lastAbort = L.endReason;
        }
        if (anyActive)
            return;
        if (anyDone || lastAbort.empty())
            Finish("done");
        else if (g.laneCount == 1)
            Finish(lastAbort);
        else
            Finish("aborted: all lanes gone (last " + lastAbort + ")");
    }

    bool StartDuelBench(ChatHandler* handler, std::string const& sa, std::string const& sb, uint32 rounds,
                        uint32 season, int pvpMask, uint32 lanes, std::string const& tokens = "")
    {
        if (g.running)
        {
            handler->SendSysMessage("Bench already running (.bench status / .bench stop).");
            return false;
        }
        if (ArenaBench::Running() || BgBench::Running())
        {
            handler->SendSysMessage("An arena bench is running; stop it first (.bench stop).");
            return false;
        }
        SideSpec s[2];
        if (!ParseSide(sa, s[0]) || !ParseSide(sb, s[1]))
        {
            handler->SendSysMessage("Usage: .bench duel <class[:tab[p]]> <class[:tab[p]]> [rounds] [season 0-4] [pvp mask 0-15: 1=A 2=B bt pvp, 4=A 8=B legacy v22 AI] "
                                    "[lanes 1-10]. Classes: warrior paladin hunter rogue priest dk shaman mage warlock druid; tab 0-2; "
                                    "p suffix = that tree's PvP premade talents, e suffix = its PvE premade (default: PvP, BotTactics.PvpLoadout.Bench), e.g. hunter:1p, mage:2e.");
            return false;
        }
        if (lanes < 1 || lanes > MAX_LANES)
        {
            handler->SendSysMessage("Lanes must be 1-" + std::to_string(MAX_LANES) + ".");
            return false;
        }

        std::vector<ObjectGuid> used;
        std::vector<ObjectGuid> pickA, pickB;
        uint32 gotA = PickBots(s[0].cls, lanes, used, pickA);
        uint32 gotB = PickBots(s[1].cls, lanes, used, pickB);
        if (gotA < lanes || gotB < lanes)
        {
            std::string msg = "Not enough addclass characters for " + std::to_string(lanes) + " lane(s): need " +
                              std::to_string(lanes) + " " + s[0].name + " + " + std::to_string(lanes) + " " + s[1].name +
                              " (distinct), pool has " + std::to_string(PoolSize(s[0].cls)) + " " + s[0].name;
            if (s[1].cls != s[0].cls)
                msg += " and " + std::to_string(PoolSize(s[1].cls)) + " " + s[1].name;
            msg += " (Playerbots.AddClassAccountPoolSize).";
            handler->SendSysMessage(msg);
            Say(msg);
            return false;
        }
        // brain numbers per side (brain/Params.h, self-tuning): pA=key=value,key:value ... / pB=...; anything else
        // after the numbers is an error, so a typo never runs as the defaults
        {
            std::string items[2], bad;
            std::istringstream in(tokens);
            std::string tok;
            while (in >> tok)
            {
                std::string low = tok;
                std::transform(low.begin(), low.end(), low.begin(), ::tolower);
                if (low.rfind("pa=", 0) == 0 || low.rfind("pb=", 0) == 0 || low.rfind("paramsa=", 0) == 0 || low.rfind("paramsb=", 0) == 0)
                {
                    int sd = low[low.find('=') - 1] == 'b' ? 1 : 0;
                    items[sd] += (items[sd].empty() ? "" : ",") + tok.substr(tok.find('=') + 1);
                }
                else
                    bad += " unknown token '" + tok + "'";
            }
            for (int sd = 0; sd < 2 && bad.empty(); ++sd)
            {
                std::string err = Brain::SetBenchParams(sd, items[sd]);
                if (!err.empty())
                    bad += std::string(sd ? " pB:" : " pA:") + err;
            }
            if (!bad.empty())
            {
                Brain::SetBenchParams(0, "");
                Brain::SetBenchParams(1, "");
                std::string msg = "Bench not started (brain params):" + bad;
                handler->SendSysMessage(msg);
                Say(msg);
                return false;
            }
        }

        g = BenchState();
        g.spec[0] = s[0];
        g.spec[1] = s[1];
        g.laneCount = lanes;
        g.rounds = std::clamp<uint32>(rounds, 1, 500);
        g.season = std::min<uint32>(season, 4);
        g.mapId = sConfigMgr->GetOption<uint32>("BotTactics.Bench.MapId", 1);
        g.x = sConfigMgr->GetOption<float>("BotTactics.Bench.X", 16226.0f);
        g.y = sConfigMgr->GetOption<float>("BotTactics.Bench.Y", 16257.0f);
        g.z = sConfigMgr->GetOption<float>("BotTactics.Bench.Z", 13.2f);
        g.gap = sConfigMgr->GetOption<float>("BotTactics.Bench.Gap", 24.0f);
        g.startGap = sConfigMgr->GetOption<float>("BotTactics.Bench.StartGap", 25.0f);
        g.laneSpacing = sConfigMgr->GetOption<float>("BotTactics.Bench.LaneSpacing", 40.0f);
        g.timeoutMs = sConfigMgr->GetOption<uint32>("BotTactics.Bench.RoundTimeoutSecs", 150) * 1000;
        // A healer spec on either side is legitimately slow to kill in a 1v1: frost mage vs disc priest ran into the 150 s
        // cap in 8-9 of 32 rounds with the mage busy the whole time and the priest low on mana, and those draws hid the
        // real result. Such pairings get BotTactics.Bench.HealerRoundTimeoutSecs (300) instead.
        if (IsHealerSpec(g.spec[0]) || IsHealerSpec(g.spec[1]))
            g.timeoutMs = std::max(g.timeoutMs,
                sConfigMgr->GetOption<uint32>("BotTactics.Bench.HealerRoundTimeoutSecs", 300) * 1000);
        // Healer dampening (arena-style): healer pairings otherwise stalemate to the time limit (Disc vs Holy paladin:
        // 16 of 16 draws, both at 85-100% HP for 300 s)
        g_healerDamp = (IsHealerSpec(g.spec[0]) || IsHealerSpec(g.spec[1])) &&
                       sConfigMgr->GetOption<bool>("BotTactics.Bench.HealerDampening", true);
        // full dampening (-100%) is reached at 390 s: give the round time to end in a kill (v126 with the 300 s limit:
        // Disc vs Holy paladin still timed out at 65% / 91% HP, healing -70%)
        if (g_healerDamp)
            g.timeoutMs = std::max<uint32>(g.timeoutMs, 480000);

        char stamp[32];
        std::time_t now = std::time(nullptr);
        std::strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", std::localtime(&now));
        std::string dir = sConfigMgr->GetOption<std::string>("LogsDir", ".");
        if (dir.empty())
            dir = ".";
        g.csvPath = dir + "/bench_" + stamp + "_" + s[0].FileTag() + "_vs_" + s[1].FileTag() + ".csv";
        g.csv.open(g.csvPath, std::ios::out | std::ios::trunc);
        g.csv << "round,lane,A,B,result,end_type,duration_ms,"
                 "A_dmg,A_heal,A_casts,A_interrupts,A_cc,A_trinket,A_hp_end,"
                 "B_dmg,B_heal,B_casts,B_interrupts,B_cc,B_trinket,B_hp_end\n";

        g.pvpMask = pvpMask;
        g_laneCount = 0;
        for (uint32 l = 0; l < MAX_LANES; ++l)
        {
            g_lanes[l].ResetRound();
            g_lanes[l].raw[0] = 0;
            g_lanes[l].raw[1] = 0;
        }
        std::string placeReport;
        PlaceLanes(lanes, placeReport);
        Say(placeReport);
        std::string pairs;
        for (uint32 l = 0; l < lanes; ++l)
        {
            Lane& L = g.lanes[l];
            L.guid[0] = pickA[l];
            L.guid[1] = pickB[l];
            g_lanes[l].raw[0] = L.guid[0].GetRawValue();
            g_lanes[l].raw[1] = L.guid[1].GetRawValue();
            // "bt pvp" per side: mask bit 0 = A, bit 1 = B; -1 = follow the global switch.
            BotTactics::SetPvpOverride(L.guid[0], pvpMask < 0 ? -1 : ((pvpMask & 1) ? 1 : 0));
            BotTactics::SetPvpOverride(L.guid[1], pvpMask < 0 ? -1 : ((pvpMask & 2) ? 1 : 0));
            // Legacy AI per side (A/B bench vs the v22 class logic): mask bit 2 = A, bit 3 = B.
            PlayerbotAI::SetLegacyPvp(L.guid[0], pvpMask > 0 && (pvpMask & 4));
            PlayerbotAI::SetLegacyPvp(L.guid[1], pvpMask > 0 && (pvpMask & 8));
            // PvP brain in the duel (Brain.Duel path): mask 16 = A, 32 = B; + 256 / 512 = melee specs too.
            for (int sd = 0; sd < 2; ++sd)
                Brain::SetOverride(L.guid[sd], pvpMask < 0 ? -1
                                                          : ((pvpMask & (sd == 0 ? 16 : 32)) ? ((pvpMask & (sd == 0 ? 256 : 512)) ? 2 : 1) : 0));
            for (int sd = 0; sd < 2; ++sd)
                Brain::SetParamSide(L.guid[sd], sd);
            for (ObjectGuid const& gd : L.guid)
                if (!ObjectAccessor::FindConnectedPlayer(gd))
                    sRandomPlayerbotMgr.AddPlayerBot(gd, 0);
            L.st = St::LoggingIn;
            L.stMs = 0;
            if (!pairs.empty())
                pairs += ", ";
            pairs += std::to_string(L.guid[0].GetCounter()) + "/" + std::to_string(L.guid[1].GetCounter());
        }
        // v113 pairing rotation / mirror side swap (see BenchState::rotate)
        g.rotate = sConfigMgr->GetOption<bool>("BotTactics.Bench.RotatePairs", true);
        g.debugStats = sConfigMgr->GetOption<bool>("BotTactics.Bench.DebugStats", false);
        {
            std::lock_guard<std::mutex> lk(g_bdMx);
            g_bd.clear();
        }
        g_bdOn = sConfigMgr->GetOption<bool>("BotTactics.Bench.DebugBreakdown", false);
        g.worldLeash = sConfigMgr->GetOption<float>("BotTactics.Bench.WorldLeash", 60.0f);
        g.mirror = g.rotate && s[0].Label() == s[1].Label();
        g.poolOrder.clear();
        g.poolFree.clear();
        g.aRounds.clear();
        if (g.rotate)
        {
            for (uint32 l = 0; l < lanes; ++l)
            {
                if (g.mirror)
                {
                    g.poolOrder.push_back(pickA[l]);
                    g.aRounds[pickA[l].GetRawValue()] = 1; // first round: lane l's A is side A
                }
                g.poolOrder.push_back(pickB[l]);
            }
            g.poolFree.assign(g.poolOrder.size(), false);
        }
        BotTactics::ResetBenchGearPins();
        g_laneCount = lanes;
        g.running = true;
        PvpTelemetry::RunStart("duel", g.csvPath);

        std::string msg = "Bench started: " + s[0].Label() + " vs " + s[1].Label() + " (guids A/B per lane: " + pairs + "), " +
                          std::to_string(g.rounds) + " rounds, season " + std::to_string(g.season) + ", " +
                          std::to_string(lanes) + " lane(s). CSV: " + g.csvPath + " | brain params A: " +
                          Brain::ParamsReport(1) + " | B: " + Brain::ParamsReport(2);
        handler->SendSysMessage(msg);
        Say(msg);
        return true;
    }
}

class BotTacticsBenchCommand : public CommandScript
{
public:
    BotTacticsBenchCommand() : CommandScript("BotTacticsBenchCommand") {}

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable benchTable = {
            {"duel", HandleDuel, SEC_GAMEMASTER, Console::Yes},
            {"arena", HandleArena, SEC_GAMEMASTER, Console::Yes},
            {"bg", HandleBg, SEC_GAMEMASTER, Console::Yes},
            {"status", HandleStatus, SEC_GAMEMASTER, Console::Yes},
            {"stop", HandleStop, SEC_GAMEMASTER, Console::Yes},
            {"telemetry", HandleTelemetry, SEC_GAMEMASTER, Console::Yes},
            {"record", HandleRecord, SEC_GAMEMASTER, Console::Yes},
            {"scenario", HandleScenario, SEC_GAMEMASTER, Console::Yes},
        };
        static ChatCommandTable root = {
            {"bench", benchTable},
        };
        return root;
    }

    static bool HandleDuel(ChatHandler* handler, std::string a, std::string b, Optional<uint32> rounds,
                           Optional<uint32> season, Optional<uint32> pvpMask, Optional<uint32> lanes, Tail rest)
    {
        return StartDuelBench(handler, a, b, rounds.value_or(10), season.value_or(1),
                              pvpMask ? int(std::min<uint32>(*pvpMask, 2047) /* 1024 = open-world fight */) : -1, lanes.value_or(1),
                              std::string(rest));
    }

    // ".bench arena ...": ArenaBench.cpp parses the rest of the line.
    static bool HandleArena(ChatHandler* handler, Tail rest)
    {
        return ArenaBench::HandleCommand(handler, std::string(rest));
    }

    // ".bench bg ...": BgBench.cpp parses the rest of the line.
    static bool HandleBg(ChatHandler* handler, Tail rest)
    {
        if (ArenaBench::Running())
        {
            handler->SendSysMessage("An arena bench is running; stop it first (.bench stop).");
            return false;
        }
        return BgBench::HandleCommand(handler, std::string(rest));
    }

    // ".bench record on|off|status": fight recorder (FightRecorder.h).
    static bool HandleRecord(ChatHandler* handler, Tail rest)
    {
        return FightRecorder::HandleCommand(handler, std::string(rest));
    }

    // ".bench scenario <name|list> [reps]": scenario tests on the arena bench (ArenaBench.cpp).
    static bool HandleScenario(ChatHandler* handler, Tail rest)
    {
        return ArenaBench::HandleScenario(handler, std::string(rest));
    }

    // ".bench telemetry on|off|status": PvP behaviour telemetry (PvpTelemetry.cpp).
    static bool HandleTelemetry(ChatHandler* handler, Tail rest)
    {
        return PvpTelemetry::HandleCommand(handler, std::string(rest));
    }

    static bool HandleStatus(ChatHandler* handler)
    {
        if (BgBench::Running())
        {
            BgBench::Status(handler);
            return true;
        }
        if (ArenaBench::Running())
        {
            ArenaBench::Status(handler);
            return true;
        }
        std::ostringstream out;
        out << "Bench: " << (g.running ? "running" : "idle");
        if (g.running)
            out << " | " << g.spec[0].Label() << " vs " << g.spec[1].Label() << " | round " << g.round << "/" << g.rounds << " (claimed " << g.claimed
                << ") | wins A " << g.wins[0] << " B " << g.wins[1] << " draws " << g.draws << " | lanes "
                << g.laneCount << " | " << g.csvPath;
        handler->SendSysMessage(out.str());
        if (!g.running)
            return true;
        for (uint32 l = 0; l < g.laneCount; ++l)
        {
            Lane const& L = g.lanes[l];
            std::ostringstream ln;
            ln << "  " << LaneTag(l) << ": " << StName(L.st);
            if (L.st == St::Idle && !L.endReason.empty())
                ln << " (" << L.endReason << ")";
            ln << " | guids " << L.guid[0].GetCounter() << " vs " << L.guid[1].GetCounter() << " | y "
               << int32(L.y) << " | rounds " << L.done << (L.claimed ? " +1 running" : "");
            handler->SendSysMessage(ln.str());
        }
        return true;
    }

    static bool HandleStop(ChatHandler* handler)
    {
        if (BgBench::Running())
        {
            BgBench::Stop(handler);
            return true;
        }
        if (ArenaBench::Running())
        {
            ArenaBench::Stop(handler);
            return true;
        }
        if (!g.running)
        {
            handler->SendSysMessage("Bench is idle.");
            return true;
        }
        Finish("stopped by command"); // interrupts duels and logs out every lane's fighters
        handler->SendSysMessage("Bench stopped.");
        return true;
    }
};

class BotTacticsBenchWorld : public WorldScript
{
public:
    BotTacticsBenchWorld() : WorldScript("BotTacticsBenchWorld", {WORLDHOOK_ON_UPDATE}) {}

    void OnUpdate(uint32 diff) override { Tick(diff); }
};

class BotTacticsBenchPlayer : public PlayerScript
{
public:
    BotTacticsBenchPlayer()
        : PlayerScript("BotTacticsBenchPlayer", {PLAYERHOOK_ON_DUEL_START, PLAYERHOOK_ON_DUEL_END, PLAYERHOOK_ON_SPELL_CAST})
    {
    }

    void OnPlayerDuelStart(Player* p1, Player* p2) override
    {
        int f1 = FighterOf(p1);
        int f2 = FighterOf(p2);
        if (f1 >= 0 && f2 >= 0 && f1 / 2 == f2 / 2 && f1 != f2)
            g_lanes[f1 / 2].duelStarted = true;
    }

    void OnPlayerDuelEnd(Player* winner, Player* loser, DuelCompleteType type) override
    {
        int fw = FighterOf(winner);
        int fl = FighterOf(loser);
        if (fw < 0 || fl < 0 || fw / 2 != fl / 2)
            return;
        LaneShared& sh = g_lanes[fw / 2];
        sh.winnerRaw = winner->GetGUID().GetRawValue();
        sh.endType = int(type);
        sh.duelEnded = true;
    }

    void OnPlayerSpellCast(Player* player, Spell* spell, bool /*skipCheck*/) override
    {
        if (!spell)
            return;
        int f = FighterOf(player);
        if (f < 0)
            return;
        LaneShared& sh = g_lanes[f / 2];
        if (!sh.live)
            return;
        SpellInfo const* info = spell->GetSpellInfo();
        if (!info)
            return;
        SideStats& st = sh.stats[f % 2];
        ++st.casts;
        if (info->HasEffect(SPELL_EFFECT_INTERRUPT_CAST))
            ++st.interrupts;
        if (info->GetAllEffectsMechanicMask() & CC_MECHANIC_MASK)
            ++st.cc;
        if (info->Id == 42292 || info->Id == 59752 || info->Id == 7744)
            ++st.trinket;
    }
};

class BotTacticsBenchUnit : public UnitScript
{
public:
    BotTacticsBenchUnit()
        : UnitScript("BotTacticsBenchUnit", true, {UNITHOOK_ON_DAMAGE, UNITHOOK_ON_HEAL, UNITHOOK_MODIFY_HEAL_RECEIVED, UNITHOOK_ON_AURA_APPLY,
                                                   UNITHOOK_MODIFY_SPELL_DAMAGE_TAKEN, UNITHOOK_MODIFY_PERIODIC_DAMAGE_AURAS_TICK,
                                                   UNITHOOK_MODIFY_MELEE_DAMAGE})
    {
    }

    // DebugBreakdown: remember the spell of the hit / heal the core is about to deal (see BdNote)
    void ModifySpellDamageTaken(Unit* target, Unit* attacker, int32& /*damage*/, SpellInfo const* si) override
    {
        BdNote(target, attacker, si ? si->Id : BD_UNKNOWN);
    }

    void ModifyPeriodicDamageAurasTick(Unit* target, Unit* attacker, uint32& /*damage*/, SpellInfo const* si) override
    {
        BdNote(target, attacker, si ? si->Id : BD_UNKNOWN);
    }

    void ModifyMeleeDamage(Unit* target, Unit* attacker, uint32& /*damage*/) override
    {
        BdNote(target, attacker, 0);
    }

    // Healer dampening (see g_healerDamp). The core passes (healer, target) from HealBySpell and (target, caster) from
    // periodic heals, so either unit may be the fighter.
    void ModifyHealReceived(Unit* u1, Unit* u2, uint32& heal, SpellInfo const* spellInfo) override
    {
        BdNote(u1, u2, spellInfo ? spellInfo->Id : BD_UNKNOWN);
        if (!g_healerDamp || !heal)
            return;
        int f = FighterOf(u1);
        if (f < 0)
            f = FighterOf(u2);
        if (f < 0 || !g_lanes[f / 2].live)
            return;
        if (uint32 pct = DampeningPct(g_lanes[f / 2]))
            heal = uint32(uint64(heal) * (100 - pct) / 100);
    }

    // Dampening covers absorb shields too (PW:Shield, Sacred Shield, Ice Barrier ...): v127 Disc vs Holy paladin at
    // -100% healing still timed out - both OOM, the paladin's Sacred Shield (a fresh absorb every 6 s) ate the wand.
    void OnAuraApply(Unit* unit, Aura* aura) override
    {
        if (!g_healerDamp || !aura)
            return;
        int f = FighterOf(unit);
        if (f < 0 || !g_lanes[f / 2].live)
            return;
        uint32 pct = DampeningPct(g_lanes[f / 2]);
        if (!pct)
            return;
        for (uint8 i = 0; i < MAX_SPELL_EFFECTS; ++i)
            if (AuraEffect* eff = aura->GetEffect(i))
                if (eff->GetAuraType() == SPELL_AURA_SCHOOL_ABSORB && eff->GetAmount() > 0)
                    eff->ChangeAmount(int32(int64(eff->GetAmount()) * (100 - pct) / 100));
    }

    void OnDamage(Unit* attacker, Unit* victim, uint32& damage) override
    {
        uint32 bdSpell = g_bdOn.load(std::memory_order_relaxed) ? BdTake(attacker, victim) : 0;
        int fa = FighterOf(attacker);
        if (fa < 0 || !g_lanes[fa / 2].live)
            return;
        // Victim must be the other side of the same lane.
        if (FighterOf(victim) == (fa ^ 1))
        {
            g_lanes[fa / 2].stats[fa % 2].dmg += damage;
            if (g_bdOn.load(std::memory_order_relaxed) && damage)
                BdAdd(fa % 2, 0, bdSpell, damage);
        }
    }

    void OnHeal(Unit* healer, Unit* receiver, uint32& gain) override
    {
        if (g_bdOn.load(std::memory_order_relaxed))
        {
            uint32 bdSpell = BdTake(healer, receiver);
            int fr = FighterOf(receiver);
            if (fr >= 0 && gain && g_lanes[fr / 2].live && receiver->IsPlayer())
                BdAdd(fr % 2, 1, bdSpell, gain);
        }
        int fh = FighterOf(healer);
        if (fh < 0 || !g_lanes[fh / 2].live)
            return;
        if (FighterOf(receiver) == fh)
            g_lanes[fh / 2].stats[fh % 2].heal += gain;
    }
};

namespace
{
    // v114: one gear list per bench spec key (see BotTactics::PinBenchGear). World thread only (both bench Preps).
    struct GearPin
    {
        std::string ref;
        uint32 entry[EQUIPMENT_SLOT_END] = {};
        uint32 ench[EQUIPMENT_SLOT_END][PRISMATIC_ENCHANTMENT_SLOT + 1] = {};
    };
    std::map<std::string, GearPin> g_gearPins;

    bool PinnedSlot(uint8 slot) { return slot != EQUIPMENT_SLOT_BODY && slot != EQUIPMENT_SLOT_TABARD; }
    // permanent enchant, gems, socket bonus, belt buckle - not TEMP (poisons / oils, applied by the bot in the fight)
    bool PinnedEnchant(uint8 e) { return e != TEMP_ENCHANTMENT_SLOT; }
}

uint32 BotTactics::ClearBenchBags(Player* p)
{
    return p ? DestroyBagGear(p) : 0;
}

void BotTactics::ResetBenchGearPins()
{
    g_gearPins.clear();
}

std::string BotTactics::PinBenchGear(Player* p, std::string const& specKey)
{
    if (!p)
        return "";
    // per faction: the CC-break medallion is a faction item (same stats), arena bench team B is Horde
    std::string const key = specKey + (p->GetTeamId() == TEAM_ALLIANCE ? "/A" : "/H");
    auto it = g_gearPins.find(key);
    if (it == g_gearPins.end())
    {
        GearPin pin;
        pin.ref = p->GetName();
        for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
        {
            Item* item = PinnedSlot(slot) ? p->GetItemByPos(INVENTORY_SLOT_BAG_0, slot) : nullptr;
            if (!item)
                continue;
            pin.entry[slot] = item->GetEntry();
            for (uint8 e = PERM_ENCHANTMENT_SLOT; e <= PRISMATIC_ENCHANTMENT_SLOT; ++e)
                if (PinnedEnchant(e))
                    pin.ench[slot][e] = item->GetEnchantmentId(EnchantmentSlot(e));
        }
        g_gearPins.emplace(key, pin);
        return "gear pin " + key + ": reference";
    }
    GearPin const& pin = it->second;
    uint32 swapped = 0, enchanted = 0, failed = 0;
    std::string failedSlots;
    // 1) drop every mismatching item first (unique rings can sit in the other finger slot)
    for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
    {
        if (!PinnedSlot(slot))
            continue;
        Item* item = p->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
        if (item && item->GetEntry() != pin.entry[slot])
        {
            p->DestroyItem(INVENTORY_SLOT_BAG_0, slot, true);
            ++swapped;
        }
    }
    // 2) equip the reference's entry in each slot that is now empty
    for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
    {
        if (!PinnedSlot(slot) || !pin.entry[slot] || p->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
            continue;
        uint16 dest = 0;
        if (p->CanEquipNewItem(slot, dest, pin.entry[slot], false) != EQUIP_ERR_OK || !p->EquipNewItem(dest, pin.entry[slot], true))
        {
            ++failed;
            failedSlots += " " + std::to_string(slot) + ":" + std::to_string(pin.entry[slot]);
        }
    }
    // 3) the reference's enchants and gems on every pinned item
    for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
    {
        Item* item = PinnedSlot(slot) ? p->GetItemByPos(INVENTORY_SLOT_BAG_0, slot) : nullptr;
        if (!item || item->GetEntry() != pin.entry[slot])
            continue;
        bool changed = false;
        for (uint8 e = PERM_ENCHANTMENT_SLOT; e <= PRISMATIC_ENCHANTMENT_SLOT; ++e)
        {
            EnchantmentSlot es = EnchantmentSlot(e);
            if (!PinnedEnchant(e) || item->GetEnchantmentId(es) == pin.ench[slot][e])
                continue;
            p->ApplyEnchantment(item, es, false);
            if (pin.ench[slot][e])
                item->SetEnchantment(es, pin.ench[slot][e], 0, 0);
            else
                item->ClearEnchantment(es);
            p->ApplyEnchantment(item, es, true);
            changed = true;
            ++enchanted;
        }
        if (changed)
            p->SetVisibleItemSlot(slot, item);
    }
    return "gear pin " + key + " (ref " + pin.ref + "): " + std::to_string(swapped) + " item(s) swapped, " +
           std::to_string(enchanted) + " enchant/gem slot(s) set" +
           (failed ? ", " + std::to_string(failed) + " FAILED (slot:entry" + failedSlots + ")" : "");
}

std::string BotTactics::NormalizeBenchFighter(Player* p)
{
    if (!p)
        return "";
    // same state on every bench and lane: no spells of foreign talents, no saved non-passive auras (trinket
    // stacks, Forbearance, Hypothermia, mounts ... from earlier runs), no spare gear in the bags
    uint32 purged = PurgeForeignTalentSpells(p);
    p->RemoveAppliedAuras([](AuraApplication const* aurApp) { return !aurApp->GetBase()->IsPassive(); });
    if (Pet* pet = p->GetPet())
        pet->RemoveAppliedAuras([](AuraApplication const* aurApp) { return !aurApp->GetBase()->IsPassive(); });
    uint32 bagGear = DestroyBagGear(p);
    return "normalized: " + std::to_string(purged) + " foreign talent spell(s), " + std::to_string(bagGear) +
           " spare gear item(s) removed";
}

bool BotTactics::DuelBenchRunning()
{
    return g.running;
}

bool BotTactics::DuelBenchFighter(Player* bot)
{
    return FighterOf(bot) >= 0;
}

void AddSC_bot_tactics_bench()
{
    new BotTacticsBenchCommand();
    new BotTacticsBenchWorld();
    new BotTacticsBenchPlayer();
    new BotTacticsBenchUnit();
}
