/*
 * mod-bot-tactics - PvP behaviour telemetry for the duel bench (Bench.cpp) and the arena bench
 * (ArenaBench.cpp). Goal: find out automatically what each class/spec bot fails to do in PvP.
 *
 * While a bench run is active and telemetry is on (BotTactics.Telemetry.Enable, live switch
 * ".bench telemetry on|off|status"), every bench bot of a started match is recorded:
 *   - every successful, non-triggered cast (own and pet casts; spell, time, target kind and name)
 *   - interrupts (casts of spells with an interrupt effect; "landed" = the target was casting)
 *   - CC applied to an enemy bench bot, by mechanic (aura applications, so DR immunity is not counted)
 *   - dispels (harmful aura removed from an ally) / purges (helpful aura removed from an enemy)
 *   - defensive cooldowns (BotTactics.Telemetry.DefensiveSpells + built-in list)
 *   - PvP trinket / EMFH / WotF uses, CC streak length when used, long-CC (> 2 s) episodes and
 *     whether a trinket was ready in them
 *   - time in hard CC, silence, root
 *   - damage into an enemy under breakable CC (Polymorph, Blind, Gouge, Sap, Repentance, Fear, Hex,
 *     Freezing Trap, ...) caused by the CC caster itself or by a teammate ("CC broken by own team")
 *   - idle time: alive, not CC'd, a visible enemy bench bot within 40 yd, no cast for 1.5 s, not
 *     casting / channeling / auto-repeating / melee-attacking
 *   - deaths, teammates' HP at the death, own HP when a teammate died
 *   - the PvP-relevant spells each bot knows (for the "NEVER USED" list)
 *
 * Files (LogsDir, next to the bench CSV; <run> = bench CSV name without "bench_" and ".csv"):
 *   pvp_telemetry_<run>.csv          one row per bot per match
 *   pvp_telemetry_<run>_casts.csv    one row per cast (BotTactics.Telemetry.CastLog = 1)
 *   pvp_telemetry_<run>_summary.txt  per class:spec, written at the end of the run
 *
 * Threading: RunStart / MatchStart / MatchEnd / RunEnd and the sampling tick run on the world thread
 * (never concurrent with map updates). Hooks run on map threads: an unlocked atomic guid scan finds
 * the bot, then the lane's mutex guards its record. With no match running every hook returns after
 * one atomic load.
 */

#include "PvpTelemetry.h"

#include "Chat.h"
#include "Config.h"
#include "GameTime.h"
#include "Item.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "Pet.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "SharedDefines.h"
#include "Spell.h"
#include "SpellAuraEffects.h"
#include "SpellAuras.h"
#include "SpellInfo.h"
#include "SpellMgr.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace
{
    constexpr uint32 MAX_LANES = 16;
    constexpr uint32 MAX_BOTS = 10; // per lane (5v5)
    constexpr uint32 MAX_SLOTS = MAX_LANES * MAX_BOTS;
    constexpr uint32 MAX_EVENTS = 20000; // per bot per match
    constexpr uint32 SAMPLE_MS = 100;
    constexpr uint32 GCD_IDLE_MS = 1500;
    constexpr uint32 LONG_CC_MS = 2000;
    constexpr float ENGAGE_RANGE = 40.0f;

    constexpr uint32 SPELL_MEDALLION = 42292;
    constexpr uint32 SPELL_EMFH = 59752;
    constexpr uint32 SPELL_WOTF = 7744;
    constexpr uint32 SPELL_SPIRIT_OF_REDEMPTION = 27827;

    constexpr uint64 M(Mechanics m) { return 1ULL << m; }

    // Hard loss of control (time in CC, trinket metrics).
    constexpr uint64 LOC_MASK = M(MECHANIC_CHARM) | M(MECHANIC_DISORIENTED) | M(MECHANIC_FEAR) | M(MECHANIC_SLEEP) |
                                M(MECHANIC_STUN) | M(MECHANIC_KNOCKOUT) | M(MECHANIC_POLYMORPH) | M(MECHANIC_BANISH) |
                                M(MECHANIC_HORROR) | M(MECHANIC_SAPPED);
    constexpr uint64 ROOT_MASK = M(MECHANIC_ROOT) | M(MECHANIC_FREEZE);
    constexpr uint64 SILENCE_MASK = M(MECHANIC_SILENCE);
    // CC applied (counted by mechanic) and PvP relevance for the NEVER USED list.
    constexpr uint64 CC_MASK = LOC_MASK | ROOT_MASK | SILENCE_MASK | M(MECHANIC_DISARM);
    constexpr uint64 RELEVANT_MASK = CC_MASK | M(MECHANIC_INTERRUPT);

    // First ranks; every rank is matched (GetFirstRankSpell on both sides).
    char const* const DEFAULT_DEFENSIVES =
        // paladin
        "642,498,1022,6940,1044,633,31821,64205,"
        // mage
        "45438,11426,1953,66,"
        // death knight
        "48792,48707,51052,49039,55233,48982,"
        // rogue
        "5277,31224,1856,2983,"
        // druid
        "22812,61336,22842,"
        // priest
        "33206,47788,47585,19236,"
        // warrior
        "871,12975,23920,55694,3411,18499,"
        // hunter
        "19263,5384,781,53271,"
        // shaman
        "30823,8177,"
        // warlock (Shadow Ward)
        "6229,"
        // racials (WotF / EMFH count as trinket)
        "20594,20589,58984";

    // Never-used noise: PvE-only CC (Turn Evil, Scare Beast).
    char const* const DEFAULT_IGNORE = "10326,1513";

    enum TargetKind : uint8
    {
        TK_NONE,
        TK_SELF,
        TK_GROUND,
        TK_OWN_PET,
        TK_ALLY,
        TK_ALLY_PET,
        TK_ENEMY,
        TK_ENEMY_PET,
        TK_OTHER_PLAYER,
        TK_NPC,
    };

    char const* KindName(uint8 k)
    {
        switch (k)
        {
            case TK_SELF: return "self";
            case TK_GROUND: return "ground";
            case TK_OWN_PET: return "own_pet";
            case TK_ALLY: return "ally";
            case TK_ALLY_PET: return "ally_pet";
            case TK_ENEMY: return "enemy";
            case TK_ENEMY_PET: return "enemy_pet";
            case TK_OTHER_PLAYER: return "other_player";
            case TK_NPC: return "npc";
            default: return "none";
        }
    }

    std::string MechName(uint32 m)
    {
        switch (m)
        {
            case MECHANIC_CHARM: return "charm";
            case MECHANIC_DISORIENTED: return "disorient";
            case MECHANIC_DISARM: return "disarm";
            case MECHANIC_FEAR: return "fear";
            case MECHANIC_ROOT: return "root";
            case MECHANIC_SILENCE: return "silence";
            case MECHANIC_SLEEP: return "sleep";
            case MECHANIC_STUN: return "stun";
            case MECHANIC_FREEZE: return "freeze";
            case MECHANIC_KNOCKOUT: return "incap";
            case MECHANIC_POLYMORPH: return "polymorph";
            case MECHANIC_BANISH: return "banish";
            case MECHANIC_HORROR: return "horror";
            case MECHANIC_SAPPED: return "sap";
            case MECHANIC_INTERRUPT: return "interrupt";
            default: return "mech" + std::to_string(m);
        }
    }

    uint64 NowMs()
    {
        return uint64(GameTime::GetGameTimeMS().count());
    }

    std::string SpellNameOf(uint32 id)
    {
        SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
        return si && si->SpellName[0] && *si->SpellName[0] ? std::string(si->SpellName[0]) : "spell" + std::to_string(id);
    }

    uint32 FirstRank(SpellInfo const* si)
    {
        SpellInfo const* f = si ? si->GetFirstRankSpell() : nullptr;
        return f ? f->Id : (si ? si->Id : 0);
    }

    std::string CsvSafe(std::string s)
    {
        for (char& c : s)
            if (c == ',' || c == '\n' || c == '\r' || c == '"')
                c = ' ';
        return s;
    }

    bool IsDispelSpell(SpellInfo const* si)
    {
        return si->HasEffect(SPELL_EFFECT_DISPEL) || si->HasEffect(SPELL_EFFECT_DISPEL_MECHANIC) ||
               si->HasEffect(SPELL_EFFECT_STEAL_BENEFICIAL_BUFF);
    }

    struct CastEvt
    {
        uint32 t;
        uint32 spell;
        bool pet;
        uint8 kind;
        std::string target;
    };

    struct BotRec
    {
        ObjectGuid guid;
        std::string name, spec;
        char side = 'A';

        std::unordered_map<uint32, uint32> casts; // first rank -> count
        std::unordered_set<uint32> petCast;       // first ranks cast by the pet
        std::vector<CastEvt> events;
        uint32 castsTotal = 0, autoRepeat = 0;
        uint32 intCasts = 0, intLanded = 0;
        uint32 ccApplied = 0;
        uint32 ccByMech[MAX_MECHANIC] = {};
        uint32 dispelCasts = 0, dispels = 0, purges = 0;
        std::map<uint32, uint32> defs;
        uint32 defTotal = 0;
        uint32 trinkets = 0, trinketInCc = 0, trinketInLongCc = 0;
        std::vector<uint32> trinketCcMs;
        uint32 longCc = 0, longCcReady = 0;
        uint64 ccMs = 0, silenceMs = 0, rootMs = 0;
        uint64 ccStreakStart = 0; // 0 = not in hard CC
        bool streakLong = false;
        uint32 ccBreakTeam = 0, ccBreakSelf = 0;
        uint64 ccBreakDmg = 0;
        uintptr_t lastBreakAura = 0;
        uint64 idleMs = 0, engagedMs = 0, aliveMs = 0;
        uint32 deaths = 0;
        std::vector<std::string> deathInfo;      // "t:partnerHp" per death
        std::vector<uint32> ownHpAtPartnerDeath; // own HP% when a teammate died
        uint32 partnerHpSum = 0, partnerHpN = 0;
        uint64 lastCastMs = 0;
        // interrupt: snapshot taken in CanPrepare (before an instant Kick's effects run), consumed in OnSpellCast
        uint32 pendIntSpell = 0;
        ObjectGuid pendIntCaster; // bot or its pet
        bool pendIntCasting = false;
        uint64 pendIntMs = 0;
        // dispel: between OnSpellPrepare and OnSpellCast of the same spell
        uint32 pendDispelSpell = 0;
        uint64 pendDispelMs = 0;
        // PvP-relevant spells known at match start (first ranks)
        std::set<uint32> known, knownPet;
    };

    struct LaneRec
    {
        std::mutex mx;
        bool active = false;
        uint64 startMs = 0;
        uint32 n = 0;
        BotRec bots[MAX_BOTS];
    };

    LaneRec g_lanes[MAX_LANES];
    std::atomic<bool> g_live{false};     // some lane has a started match
    std::atomic<uint64> g_raw[MAX_SLOTS]; // slot = lane * MAX_BOTS + i, 0 = none
    std::atomic<uint32> g_slotEnd{0};

    struct SpecAgg
    {
        uint32 botMatches = 0, wins = 0, losses = 0;
        uint64 durMs = 0, aliveMs = 0;
        std::map<uint32, uint32> casts;
        std::set<uint32> petCast;
        uint64 castsTotal = 0, autoRepeat = 0;
        uint32 intCasts = 0, intLanded = 0, ccApplied = 0;
        uint32 ccByMech[MAX_MECHANIC] = {};
        uint32 dispelCasts = 0, dispels = 0, purges = 0, defTotal = 0;
        std::map<uint32, uint32> defs;
        uint32 trinkets = 0, trinketInCc = 0, trinketInLongCc = 0, longCc = 0, longCcReady = 0;
        uint64 trinketCcMsSum = 0;
        uint64 ccMs = 0, silenceMs = 0, rootMs = 0, idleMs = 0, engagedMs = 0;
        uint32 ccBreakTeam = 0, ccBreakSelf = 0;
        uint64 ccBreakDmg = 0;
        uint32 deaths = 0, partnerHpSum = 0, partnerHpN = 0;
        std::set<uint32> known, knownPet;
    };

    // --- world thread only ---
    struct Session
    {
        bool open = false;
        std::string kind, runId, csvPath, castsPath, summaryPath;
        std::ofstream csv, castLog;
        uint32 matches = 0, rows = 0;
        uint64 startedAt = 0;
        std::map<std::string, SpecAgg> agg;
    } s;

    int g_override = -1;  // .bench telemetry on|off; -1 = config
    uint32 g_tickAcc = 0;

    // Built at RunStart while nothing is live; read-only afterwards (hooks read them).
    std::unordered_set<uint32> g_defensive; // first ranks
    std::unordered_set<uint32> g_ignore;    // first ranks
    bool g_castLog = true;

    bool Enabled()
    {
        if (g_override >= 0)
            return g_override == 1;
        return sConfigMgr->GetOption<bool>("BotTactics.Telemetry.Enable", false);
    }

    void Say(std::string const& msg)
    {
        LOG_INFO("module", "[Telemetry] {}", msg);
    }

    void ParseIds(std::string const& list, std::unordered_set<uint32>& out)
    {
        std::string cur;
        auto flush = [&]() {
            if (cur.empty())
                return;
            uint32 id = uint32(std::strtoul(cur.c_str(), nullptr, 10));
            cur.clear();
            if (SpellInfo const* si = sSpellMgr->GetSpellInfo(id))
                out.insert(FirstRank(si));
        };
        for (char c : list)
        {
            if (std::isdigit(static_cast<unsigned char>(c)))
                cur += c;
            else
                flush();
        }
        flush();
    }

    // Bench bot (or its pet / totem / guardian) -> slot, -1 otherwise. Lock-free.
    int SlotOfRaw(uint64 raw)
    {
        if (!raw)
            return -1;
        uint32 n = std::min<uint32>(g_slotEnd.load(std::memory_order_relaxed), MAX_SLOTS);
        for (uint32 i = 0; i < n; ++i)
            if (g_raw[i].load(std::memory_order_relaxed) == raw)
                return int(i);
        return -1;
    }

    int SlotOf(Unit const* u)
    {
        if (!u)
            return -1;
        Player const* p = u->GetCharmerOrOwnerPlayerOrPlayerItself();
        return p ? SlotOfRaw(p->GetGUID().GetRawValue()) : -1;
    }

    bool TrinketReady(Player* p)
    {
        if (p->HasSpell(SPELL_EMFH) && !p->HasSpellCooldown(SPELL_EMFH))
            return true;
        if (p->HasSpell(SPELL_WOTF) && !p->HasSpellCooldown(SPELL_WOTF))
            return true;
        for (uint8 slot : {EQUIPMENT_SLOT_TRINKET1, EQUIPMENT_SLOT_TRINKET2})
        {
            Item* it = p->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
            ItemTemplate const* proto = it ? it->GetTemplate() : nullptr;
            if (!proto)
                continue;
            for (auto const& sp : proto->Spells)
                if (sp.SpellId == int32(SPELL_MEDALLION) && !p->HasSpellCooldown(SPELL_MEDALLION))
                    return true;
        }
        return false;
    }

    bool Relevant(SpellInfo const* si)
    {
        if (!si || si->IsPassive())
            return false;
        uint32 first = FirstRank(si);
        if (g_ignore.count(first))
            return false;
        if (si->GetAllEffectsMechanicMask() & RELEVANT_MASK)
            return true;
        if (si->HasEffect(SPELL_EFFECT_INTERRUPT_CAST) || IsDispelSpell(si))
            return true;
        if (g_defensive.count(first))
            return true;
        return si->Id == SPELL_MEDALLION || si->Id == SPELL_EMFH || si->Id == SPELL_WOTF;
    }

    void CaptureKnown(Player* p, BotRec& b)
    {
        uint8 spec = p->GetActiveSpec();
        for (auto const& [id, ps] : p->GetSpellMap())
        {
            if (!ps || ps->State == PLAYERSPELL_REMOVED || !ps->Active || !ps->IsInSpec(spec))
                continue;
            SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
            if (Relevant(si))
                b.known.insert(FirstRank(si));
        }
        // Medallion comes from an item, not the spellbook.
        for (uint8 slot : {EQUIPMENT_SLOT_TRINKET1, EQUIPMENT_SLOT_TRINKET2})
            if (Item* it = p->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                if (ItemTemplate const* proto = it->GetTemplate())
                    for (auto const& sp : proto->Spells)
                        if (sp.SpellId == int32(SPELL_MEDALLION))
                            b.known.insert(SPELL_MEDALLION);
        if (Pet* pet = p->GetPet())
        {
            for (auto const& [id, ps] : pet->m_spells)
            {
                if (ps.state == PETSPELL_REMOVED || ps.active == ACT_PASSIVE)
                    continue;
                SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
                if (Relevant(si))
                {
                    b.known.insert(FirstRank(si));
                    b.knownPet.insert(FirstRank(si));
                }
            }
        }
    }

    uint8 TargetKindOf(Unit* t, Unit* caster, int botSlot, LaneRec& L, Spell* spell)
    {
        if (!t)
            return spell->m_targets.HasDst() ? TK_GROUND : TK_NONE;
        BotRec const& b = L.bots[botSlot % MAX_BOTS];
        if (t == caster && t->IsPlayer())
            return TK_SELF;
        int ts = SlotOf(t);
        if (ts == botSlot)
            return t->IsPlayer() ? TK_SELF : TK_OWN_PET;
        if (ts >= 0 && ts / int(MAX_BOTS) == botSlot / int(MAX_BOTS))
        {
            bool ally = L.bots[ts % MAX_BOTS].side == b.side;
            if (t->IsPlayer())
                return ally ? TK_ALLY : TK_ENEMY;
            return ally ? TK_ALLY_PET : TK_ENEMY_PET;
        }
        return t->IsPlayer() ? TK_OTHER_PLAYER : TK_NPC;
    }

    // --- output ---

    template <typename Map>
    std::vector<std::pair<uint32, uint32>> SortedByCount(Map const& m)
    {
        std::vector<std::pair<uint32, uint32>> v(m.begin(), m.end());
        std::sort(v.begin(), v.end(), [](auto const& a, auto const& b) {
            return a.second != b.second ? a.second > b.second : a.first < b.first;
        });
        return v;
    }

    std::string Pct(double num, double den)
    {
        if (den <= 0.0)
            return "-";
        std::ostringstream o;
        o.setf(std::ios::fixed);
        o.precision(1);
        o << 100.0 * num / den << "%";
        return o.str();
    }

    std::string F1(double v)
    {
        std::ostringstream o;
        o.setf(std::ios::fixed);
        o.precision(1);
        o << v;
        return o.str();
    }

    std::string F2(double v)
    {
        std::ostringstream o;
        o.setf(std::ios::fixed);
        o.precision(2);
        o << v;
        return o.str();
    }

    void WriteHeader()
    {
        s.csv << "run,kind,match,lane,side,spec,bot,guid,result,outcome,dur_ms,alive_ms,casts,casts_per_min,"
                 "unique_spells,auto_repeat,interrupt_casts,interrupts_landed,cc_applied,cc_by_mechanic,"
                 "dispel_casts,dispels,purges,defensives,defensive_list,trinkets,trinket_cc_ms,trinket_in_cc,"
                 "trinket_in_long_cc,long_cc_episodes,long_cc_trinket_ready,cc_ms,silence_ms,root_ms,"
                 "cc_break_team,cc_break_self,cc_break_dmg,idle_ms,engaged_ms,idle_pct,deaths,"
                 "partner_hp_at_death,own_hp_at_partner_death,top_spells\n";
        if (s.castLog.is_open())
            s.castLog << "run,match,lane,side,spec,bot,t_ms,spell_id,spell,by_pet,target_kind,target\n";
    }

    void WriteBot(uint32 lane, uint32 match, std::string const& result, uint64 durMs, BotRec const& b)
    {
        std::string outcome = "other";
        if (result.size() == 1 && (result[0] == 'A' || result[0] == 'B'))
            outcome = result[0] == b.side ? "win" : "loss";
        else if (!result.empty())
            outcome = result;

        std::ostringstream mech;
        for (uint32 m = 0; m < MAX_MECHANIC; ++m)
            if (b.ccByMech[m])
                mech << (mech.tellp() > std::streampos(0) ? ";" : "") << MechName(m) << ":" << b.ccByMech[m];
        std::ostringstream defs;
        for (auto const& [id, n] : b.defs)
            defs << (defs.tellp() > std::streampos(0) ? ";" : "") << CsvSafe(SpellNameOf(id)) << ":" << n;
        std::ostringstream tcc;
        for (uint32 v : b.trinketCcMs)
            tcc << (tcc.tellp() > std::streampos(0) ? ";" : "") << v;
        std::ostringstream death;
        for (std::string const& d : b.deathInfo)
            death << (death.tellp() > std::streampos(0) ? ";" : "") << d;
        std::ostringstream ownHp;
        for (uint32 v : b.ownHpAtPartnerDeath)
            ownHp << (ownHp.tellp() > std::streampos(0) ? ";" : "") << v;
        std::ostringstream top;
        uint32 k = 0;
        for (auto const& [id, n] : SortedByCount(b.casts))
        {
            if (k++ >= 15)
                break;
            top << (top.tellp() > std::streampos(0) ? ";" : "") << CsvSafe(SpellNameOf(id)) << (b.petCast.count(id) ? " (pet)" : "") << ":"
                << n;
        }
        double mins = durMs / 60000.0;

        s.csv << s.runId << "," << s.kind << "," << match << "," << (lane + 1) << "," << b.side << "," << b.spec << ","
              << CsvSafe(b.name) << "," << b.guid.GetCounter() << "," << result << "," << outcome << "," << durMs << ","
              << b.aliveMs << "," << b.castsTotal << "," << (mins > 0 ? F1(b.castsTotal / mins) : "0") << ","
              << b.casts.size() << "," << b.autoRepeat << "," << b.intCasts << "," << b.intLanded << ","
              << b.ccApplied << "," << mech.str() << "," << b.dispelCasts << "," << b.dispels << "," << b.purges
              << "," << b.defTotal << "," << defs.str() << "," << b.trinkets << "," << tcc.str() << ","
              << b.trinketInCc << "," << b.trinketInLongCc << "," << b.longCc << "," << b.longCcReady << ","
              << b.ccMs << "," << b.silenceMs << "," << b.rootMs << "," << b.ccBreakTeam << "," << b.ccBreakSelf
              << "," << b.ccBreakDmg << "," << b.idleMs << "," << b.engagedMs << ","
              << (b.engagedMs ? F1(100.0 * b.idleMs / b.engagedMs) : "") << "," << b.deaths << "," << death.str()
              << "," << ownHp.str() << "," << top.str() << "\n";
        ++s.rows;

        if (s.castLog.is_open())
            for (CastEvt const& e : b.events)
                s.castLog << s.runId << "," << match << "," << (lane + 1) << "," << b.side << "," << b.spec << ","
                          << CsvSafe(b.name) << "," << e.t << "," << e.spell << "," << CsvSafe(SpellNameOf(e.spell))
                          << "," << (e.pet ? 1 : 0) << "," << KindName(e.kind) << "," << CsvSafe(e.target) << "\n";
    }

    void Fold(BotRec const& b, std::string const& result, uint64 durMs)
    {
        SpecAgg& a = s.agg[b.spec];
        ++a.botMatches;
        if (result.size() == 1 && (result[0] == 'A' || result[0] == 'B'))
            ++(result[0] == b.side ? a.wins : a.losses);
        a.durMs += durMs;
        a.aliveMs += b.aliveMs;
        for (auto const& [id, n] : b.casts)
            a.casts[id] += n;
        a.petCast.insert(b.petCast.begin(), b.petCast.end());
        a.castsTotal += b.castsTotal;
        a.autoRepeat += b.autoRepeat;
        a.intCasts += b.intCasts;
        a.intLanded += b.intLanded;
        a.ccApplied += b.ccApplied;
        for (uint32 m = 0; m < MAX_MECHANIC; ++m)
            a.ccByMech[m] += b.ccByMech[m];
        a.dispelCasts += b.dispelCasts;
        a.dispels += b.dispels;
        a.purges += b.purges;
        a.defTotal += b.defTotal;
        for (auto const& [id, n] : b.defs)
            a.defs[id] += n;
        a.trinkets += b.trinkets;
        a.trinketInCc += b.trinketInCc;
        a.trinketInLongCc += b.trinketInLongCc;
        a.longCc += b.longCc;
        a.longCcReady += b.longCcReady;
        for (uint32 v : b.trinketCcMs)
            a.trinketCcMsSum += v;
        a.ccMs += b.ccMs;
        a.silenceMs += b.silenceMs;
        a.rootMs += b.rootMs;
        a.idleMs += b.idleMs;
        a.engagedMs += b.engagedMs;
        a.ccBreakTeam += b.ccBreakTeam;
        a.ccBreakSelf += b.ccBreakSelf;
        a.ccBreakDmg += b.ccBreakDmg;
        a.deaths += b.deaths;
        a.partnerHpSum += b.partnerHpSum;
        a.partnerHpN += b.partnerHpN;
        a.known.insert(b.known.begin(), b.known.end());
        a.knownPet.insert(b.knownPet.begin(), b.knownPet.end());
    }

    std::vector<std::string> NeverUsed(SpecAgg const& a)
    {
        // By name: Polymorph (Pig) counts as used when Polymorph was cast.
        std::set<std::string> castNames;
        for (auto const& [id, n] : a.casts)
            if (n)
                castNames.insert(SpellNameOf(id));
        std::set<std::string> seen;
        std::vector<std::string> out;
        for (uint32 id : a.known)
        {
            std::string nm = SpellNameOf(id);
            if (castNames.count(nm) || !seen.insert(nm).second)
                continue;
            out.push_back(nm + " (" + std::to_string(id) + (a.knownPet.count(id) ? ", pet" : "") + ")");
        }
        return out;
    }

    void WriteSummary(std::string const& why)
    {
        std::ofstream f(s.summaryPath, std::ios::out | std::ios::trunc);
        if (!f.is_open())
        {
            Say("cannot write " + s.summaryPath);
            return;
        }
        f << "PvP telemetry " << s.runId << " (" << s.kind << ") | " << why << " | matches " << s.matches
          << " | rows " << s.rows << "\n";
        f << "Per-match values are per bot-match (one bot in one match). idle% = idle / engaged time (alive, not CC'd, "
             "visible enemy within 40 yd). trinket% = long CC episodes (> 2 s hard CC) with a trinket used, of those "
             "where one was ready.\n\n";

        f << "spec            botM  win  loss  cpm   idle%  int/m  intLand/m  cc/m  disp/m  purge/m  def/m  trink/m  "
             "trinket%  ccSec/m  ccBreakTeam/m  ccBreakSelf/m  deaths/m  neverUsed\n";
        for (auto const& [spec, a] : s.agg)
        {
            double n = a.botMatches ? a.botMatches : 1;
            double mins = a.durMs / 60000.0;
            char line[512];
            std::snprintf(line, sizeof(line),
                          "%-15s %4u %4u %5u %5.1f %6s %6.2f %10.2f %5.2f %7.2f %8.2f %6.2f %8.2f %9s %8.1f %14.2f %14.2f %9.2f  %u\n",
                          spec.c_str(), a.botMatches, a.wins, a.losses, mins > 0 ? a.castsTotal / mins : 0.0,
                          Pct(double(a.idleMs), double(a.engagedMs)).c_str(), a.intCasts / n, a.intLanded / n,
                          a.ccApplied / n, a.dispels / n, a.purges / n, a.defTotal / n, a.trinkets / n,
                          Pct(a.trinketInLongCc, a.longCcReady).c_str(), a.ccMs / 1000.0 / n, a.ccBreakTeam / n,
                          a.ccBreakSelf / n, a.deaths / n, uint32(NeverUsed(a).size()));
            f << line;
        }
        f << "\n";

        for (auto const& [spec, a] : s.agg)
        {
            double n = a.botMatches ? a.botMatches : 1;
            double mins = a.durMs / 60000.0;
            f << "=== " << spec << " === bot-matches " << a.botMatches << " (win " << a.wins << ", loss " << a.losses
              << ") | fight time " << F1(mins) << " min | alive " << F1(a.aliveMs / 60000.0) << " min\n";
            f << "  casts/min " << (mins > 0 ? F1(a.castsTotal / mins) : "0") << " (" << a.castsTotal
              << " casts, auto-repeat " << a.autoRepeat << ") | idle " << Pct(double(a.idleMs), double(a.engagedMs))
              << " of " << F1(a.engagedMs / 1000.0) << " s engaged\n";
            f << "  interrupts/match " << F2(a.intCasts / n) << " (landed on a casting target " << F2(a.intLanded / n)
              << ")\n";
            std::ostringstream mech;
            for (uint32 m = 0; m < MAX_MECHANIC; ++m)
                if (a.ccByMech[m])
                    mech << (mech.tellp() > std::streampos(0) ? ", " : "") << MechName(m) << " " << F2(a.ccByMech[m] / n);
            f << "  CC applied/match " << F2(a.ccApplied / n) << (mech.tellp() > std::streampos(0) ? " [" + mech.str() + "]" : "") << "\n";
            f << "  dispels/match " << F2(a.dispels / n) << " | purges/match " << F2(a.purges / n)
              << " | dispel-type casts/match " << F2(a.dispelCasts / n) << "\n";
            std::ostringstream defs;
            for (auto const& [id, c] : SortedByCount(a.defs))
                defs << (defs.tellp() > std::streampos(0) ? ", " : "") << SpellNameOf(id) << " " << F2(c / n);
            f << "  defensives/match " << F2(a.defTotal / n) << (defs.tellp() > std::streampos(0) ? " [" + defs.str() + "]" : "") << "\n";
            f << "  trinket/EMFH/WotF uses/match " << F2(a.trinkets / n) << " (in CC " << a.trinketInCc
              << ", in CC > 2 s " << a.trinketInLongCc << ", avg CC before use "
              << (a.trinkets ? F1(a.trinketCcMsSum / 1000.0 / a.trinkets) : "-") << " s)"
              << " | long CC episodes " << a.longCc << ", trinket ready in " << a.longCcReady << ", used "
              << Pct(a.trinketInLongCc, a.longCcReady) << "\n";
            f << "  time in hard CC/match " << F1(a.ccMs / 1000.0 / n) << " s | silenced " << F1(a.silenceMs / 1000.0 / n)
              << " s | rooted " << F1(a.rootMs / 1000.0 / n) << " s\n";
            f << "  damage into own team's breakable CC: by teammate " << F2(a.ccBreakTeam / n) << "/match, by the CC "
              << "caster itself " << F2(a.ccBreakSelf / n) << "/match, dmg " << uint64(a.ccBreakDmg / n) << "/match\n";
            f << "  deaths/match " << F2(a.deaths / n) << " | avg teammate HP at own death "
              << (a.partnerHpN ? F1(double(a.partnerHpSum) / a.partnerHpN) + "%" : std::string("-")) << "\n";
            f << "  top 15 spells:";
            uint32 k = 0;
            for (auto const& [id, c] : SortedByCount(a.casts))
            {
                if (k++ >= 15)
                    break;
                f << "\n    " << k << ". " << SpellNameOf(id) << " (" << id << (a.petCast.count(id) ? ", pet" : "")
                  << ") " << c << " (" << F2(c / n) << "/match)";
            }
            f << "\n";
            std::vector<std::string> never = NeverUsed(a);
            f << "  NEVER USED (" << never.size() << "):";
            for (size_t i = 0; i < never.size(); ++i)
                f << (i ? ", " : " ") << never[i];
            f << "\n\n";
        }
    }

    void ClearLaneSlots(uint32 lane)
    {
        for (uint32 i = 0; i < MAX_BOTS; ++i)
            g_raw[lane * MAX_BOTS + i] = 0;
    }

    void RecomputeLive()
    {
        bool any = false;
        for (uint32 l = 0; l < MAX_LANES; ++l)
        {
            std::lock_guard<std::mutex> lk(g_lanes[l].mx);
            any = any || g_lanes[l].active;
        }
        g_live = any;
    }

    // --- sampling (world thread, maps idle) ---
    void SampleLane(LaneRec& L, uint64 now, uint32 dt)
    {
        Player* pl[MAX_BOTS] = {};
        bool alive[MAX_BOTS] = {};
        for (uint32 i = 0; i < L.n; ++i)
        {
            Player* p = ObjectAccessor::FindConnectedPlayer(L.bots[i].guid);
            if (p && p->IsInWorld())
            {
                pl[i] = p;
                alive[i] = p->IsAlive() && !p->HasAura(SPELL_SPIRIT_OF_REDEMPTION);
            }
        }
        for (uint32 i = 0; i < L.n; ++i)
        {
            BotRec& b = L.bots[i];
            Player* p = pl[i];
            if (!p || !alive[i])
            {
                b.ccStreakStart = 0;
                b.streakLong = false;
                continue;
            }
            b.aliveMs += dt;
            bool inCc = p->HasAuraWithMechanic(LOC_MASK);
            if (p->HasAuraWithMechanic(SILENCE_MASK))
                b.silenceMs += dt;
            if (p->HasAuraWithMechanic(ROOT_MASK))
                b.rootMs += dt;
            if (inCc)
            {
                b.ccMs += dt;
                if (!b.ccStreakStart)
                    b.ccStreakStart = now > dt ? now - dt : 1;
                if (!b.streakLong && now - b.ccStreakStart >= LONG_CC_MS)
                {
                    b.streakLong = true;
                    ++b.longCc;
                    if (TrinketReady(p))
                        ++b.longCcReady;
                }
                continue; // CC'd time is not idle time
            }
            b.ccStreakStart = 0;
            b.streakLong = false;

            bool engaged = false;
            for (uint32 j = 0; j < L.n && !engaged; ++j)
            {
                if (L.bots[j].side == b.side || !pl[j] || !alive[j])
                    continue;
                Player* e = pl[j];
                if (e->GetMap() != p->GetMap() || e->HasStealthAura() || e->HasInvisibilityAura())
                    continue;
                engaged = p->GetExactDist(e) <= ENGAGE_RANGE;
            }
            if (!engaged)
                continue;
            b.engagedMs += dt;
            bool active = (b.lastCastMs && now - b.lastCastMs < GCD_IDLE_MS) || p->IsNonMeleeSpellCast(false) ||
                          p->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL) || p->HasUnitState(UNIT_STATE_MELEE_ATTACKING);
            if (!active)
                b.idleMs += dt;
        }
    }

    void Tick(uint32 diff)
    {
        if (!g_live.load())
        {
            g_tickAcc = 0;
            return;
        }
        g_tickAcc += diff;
        if (g_tickAcc < SAMPLE_MS)
            return;
        uint32 dt = g_tickAcc;
        g_tickAcc = 0;
        uint64 now = NowMs();
        for (uint32 l = 0; l < MAX_LANES; ++l)
        {
            LaneRec& L = g_lanes[l];
            std::lock_guard<std::mutex> lk(L.mx);
            if (L.active)
                SampleLane(L, now, dt);
        }
    }
}

// ---------------------------------------------------------------------------------------------
// API (world thread)
// ---------------------------------------------------------------------------------------------

void PvpTelemetry::RunStart(char const* kind, std::string const& benchCsvPath)
{
    if (s.open)
        RunEnd("superseded by a new run");
    if (!Enabled())
        return;

    g_defensive.clear();
    g_ignore.clear();
    ParseIds(DEFAULT_DEFENSIVES, g_defensive);
    ParseIds(sConfigMgr->GetOption<std::string>("BotTactics.Telemetry.DefensiveSpells", ""), g_defensive);
    ParseIds(DEFAULT_IGNORE, g_ignore);
    ParseIds(sConfigMgr->GetOption<std::string>("BotTactics.Telemetry.IgnoreSpells", ""), g_ignore);
    g_castLog = sConfigMgr->GetOption<bool>("BotTactics.Telemetry.CastLog", true);

    std::string dir = ".";
    std::string base = benchCsvPath;
    if (size_t sl = benchCsvPath.find_last_of("/\\"); sl != std::string::npos)
    {
        dir = benchCsvPath.substr(0, sl);
        base = benchCsvPath.substr(sl + 1);
    }
    if (base.size() > 4 && base.compare(base.size() - 4, 4, ".csv") == 0)
        base.resize(base.size() - 4);
    if (base.rfind("bench_", 0) == 0)
        base = base.substr(6);
    if (base.empty())
        base = kind;

    s.open = false;
    s.agg.clear();
    s.matches = 0;
    s.rows = 0;
    s.kind = kind;
    s.runId = base;
    s.csvPath = dir + "/pvp_telemetry_" + base + ".csv";
    s.castsPath = dir + "/pvp_telemetry_" + base + "_casts.csv";
    s.summaryPath = dir + "/pvp_telemetry_" + base + "_summary.txt";
    s.csv.open(s.csvPath, std::ios::out | std::ios::trunc);
    if (!s.csv.is_open())
    {
        Say("cannot open " + s.csvPath + ", telemetry off for this run");
        return;
    }
    if (g_castLog)
        s.castLog.open(s.castsPath, std::ios::out | std::ios::trunc);
    WriteHeader();
    s.startedAt = NowMs();
    s.open = true;
    for (uint32 l = 0; l < MAX_LANES; ++l)
    {
        std::lock_guard<std::mutex> lk(g_lanes[l].mx);
        g_lanes[l].active = false;
        ClearLaneSlots(l);
    }
    g_slotEnd = 0;
    g_live = false;
    Say("recording " + s.kind + " run " + s.runId + " -> " + s.csvPath);
}

void PvpTelemetry::MatchStart(uint32 lane, std::vector<BotDesc> const& bots)
{
    if (!s.open || lane >= MAX_LANES)
        return;
    LaneRec& L = g_lanes[lane];
    {
        std::lock_guard<std::mutex> lk(L.mx);
        L.active = false;
        ClearLaneSlots(lane);
        L.n = 0;
        for (BotDesc const& d : bots)
        {
            if (L.n >= MAX_BOTS || d.guid.IsEmpty())
                continue;
            BotRec& b = L.bots[L.n];
            b = BotRec();
            b.guid = d.guid;
            b.spec = d.spec;
            b.side = d.side;
            if (Player* p = ObjectAccessor::FindConnectedPlayer(d.guid))
            {
                b.name = p->GetName();
                CaptureKnown(p, b);
            }
            else
                b.name = std::to_string(d.guid.GetCounter());
            ++L.n;
        }
        if (!L.n)
            return;
        L.startMs = NowMs();
        L.active = true;
        for (uint32 i = 0; i < L.n; ++i)
            g_raw[lane * MAX_BOTS + i] = L.bots[i].guid.GetRawValue();
    }
    if (g_slotEnd.load() < (lane + 1) * MAX_BOTS)
        g_slotEnd = (lane + 1) * MAX_BOTS;
    g_live = true;
}

void PvpTelemetry::MatchEnd(uint32 lane, uint32 match, std::string const& result)
{
    if (!s.open || lane >= MAX_LANES)
        return;
    LaneRec& L = g_lanes[lane];
    {
        std::lock_guard<std::mutex> lk(L.mx);
        if (!L.active)
            return;
        L.active = false;
        ClearLaneSlots(lane);
        uint64 now = NowMs();
        uint64 dur = now > L.startMs ? now - L.startMs : 0;
        for (uint32 i = 0; i < L.n; ++i)
        {
            WriteBot(lane, match, result, dur, L.bots[i]);
            Fold(L.bots[i], result, dur);
            L.bots[i].events.clear();
            L.bots[i].events.shrink_to_fit();
        }
        ++s.matches;
    }
    s.csv.flush();
    if (s.castLog.is_open())
        s.castLog.flush();
    RecomputeLive();
}

void PvpTelemetry::MatchDiscard(uint32 lane)
{
    if (lane >= MAX_LANES)
        return;
    {
        LaneRec& L = g_lanes[lane];
        std::lock_guard<std::mutex> lk(L.mx);
        if (!L.active)
            return;
        L.active = false;
        ClearLaneSlots(lane);
        for (uint32 i = 0; i < L.n; ++i)
            L.bots[i] = BotRec();
    }
    RecomputeLive();
}

void PvpTelemetry::RunEnd(std::string const& why)
{
    for (uint32 l = 0; l < MAX_LANES; ++l)
        MatchDiscard(l);
    g_live = false;
    g_slotEnd = 0;
    if (!s.open)
        return;
    s.open = false;
    WriteSummary(why);
    s.csv << "# " << why << " | matches " << s.matches << " | rows " << s.rows << "\n";
    s.csv.close();
    if (s.castLog.is_open())
        s.castLog.close();
    Say("run " + s.runId + " " + why + ": " + std::to_string(s.matches) + " matches, " + std::to_string(s.rows) +
        " rows | summary " + s.summaryPath);
}

bool PvpTelemetry::HandleCommand(ChatHandler* handler, std::string const& args)
{
    std::string a;
    for (char c : args)
        if (!std::isspace(static_cast<unsigned char>(c)))
            a += char(std::tolower(static_cast<unsigned char>(c)));
    if (a == "on")
    {
        g_override = 1;
        handler->SendSysMessage(s.open ? "PvP telemetry on (already recording this run)."
                                       : "PvP telemetry on: recorded from the next bench run.");
        return true;
    }
    if (a == "off")
    {
        g_override = 0;
        if (s.open)
        {
            RunEnd("telemetry turned off");
            handler->SendSysMessage("PvP telemetry off: this run's session closed, files written (" + s.summaryPath + ").");
        }
        else
            handler->SendSysMessage("PvP telemetry off.");
        return true;
    }
    if (!a.empty() && a != "status")
    {
        handler->SendSysMessage("Usage: .bench telemetry on|off|status");
        return false;
    }
    std::ostringstream out;
    out << "PvP telemetry: " << (Enabled() ? "on" : "off")
        << (g_override < 0 ? " (config BotTactics.Telemetry.Enable)" : " (set by command)");
    if (s.open)
    {
        uint32 active = 0;
        for (uint32 l = 0; l < MAX_LANES; ++l)
        {
            std::lock_guard<std::mutex> lk(g_lanes[l].mx);
            active += g_lanes[l].active ? 1 : 0;
        }
        out << " | recording " << s.kind << " run " << s.runId << " | matches " << s.matches << " rows " << s.rows
            << " | lanes in a match " << active << " | " << s.csvPath;
    }
    else if (!s.summaryPath.empty())
        out << " | no session | last summary " << s.summaryPath;
    else
        out << " | no session";
    handler->SendSysMessage(out.str());
    return true;
}

// ---------------------------------------------------------------------------------------------
// Hooks
// ---------------------------------------------------------------------------------------------

class BotTacticsTelemetryWorld : public WorldScript
{
public:
    BotTacticsTelemetryWorld() : WorldScript("BotTacticsTelemetryWorld", {WORLDHOOK_ON_UPDATE}) {}

    void OnUpdate(uint32 diff) override { Tick(diff); }
};

class BotTacticsTelemetrySpell : public AllSpellScript
{
public:
    BotTacticsTelemetrySpell()
        : AllSpellScript("BotTacticsTelemetrySpell",
                         {ALLSPELLHOOK_CAN_PREPARE, ALLSPELLHOOK_ON_PREPARE, ALLSPELLHOOK_ON_CAST})
    {
    }

    // Start of Spell::prepare, before anything runs. For instant spells OnSpellPrepare fires only after the
    // cast (and its interrupt effect) already happened, so "was the target casting" must be read here.
    // Observation only: always allows the cast.
    bool CanPrepare(Spell* spell, SpellCastTargets const* targets, AuraEffect const* /*triggeredByAura*/) override
    {
        if (!g_live.load(std::memory_order_relaxed) || !spell)
            return true;
        SpellInfo const* info = spell->GetSpellInfo();
        if (!info || spell->IsTriggered() || !info->HasEffect(SPELL_EFFECT_INTERRUPT_CAST))
            return true;
        Unit* caster = spell->GetCaster() ? spell->GetCaster()->ToUnit() : nullptr;
        if (!caster)
            return true;
        int slot = SlotOf(caster);
        if (slot < 0)
            return true;
        Unit* t = spell->m_targets.GetUnitTarget();
        if (!t && targets)
            t = targets->GetUnitTarget();
        bool casting = t && t != caster && t->IsNonMeleeSpellCast(false, false, true);
        LaneRec& L = g_lanes[slot / MAX_BOTS];
        std::lock_guard<std::mutex> lk(L.mx);
        if (!L.active)
            return true;
        BotRec& b = L.bots[slot % MAX_BOTS];
        b.pendIntSpell = info->Id;
        b.pendIntCaster = caster->GetGUID();
        b.pendIntCasting = casting;
        b.pendIntMs = NowMs();
        return true;
    }

    // Which dispel is in flight.
    void OnSpellPrepare(Spell* spell, Unit* caster, SpellInfo const* info) override
    {
        if (!g_live.load(std::memory_order_relaxed) || !spell || !caster || !info)
            return;
        bool dispel = IsDispelSpell(info);
        if (!dispel)
            return;
        int slot = SlotOf(caster);
        if (slot < 0)
            return;
        LaneRec& L = g_lanes[slot / MAX_BOTS];
        std::lock_guard<std::mutex> lk(L.mx);
        if (!L.active)
            return;
        BotRec& b = L.bots[slot % MAX_BOTS];
        if (dispel)
        {
            b.pendDispelSpell = info->Id;
            b.pendDispelMs = NowMs();
        }
    }

    // Successful cast (after the immediate effects).
    void OnSpellCast(Spell* spell, Unit* caster, SpellInfo const* info, bool /*skipCheck*/) override
    {
        if (!g_live.load(std::memory_order_relaxed) || !spell || !caster || !info)
            return;
        int slot = SlotOf(caster);
        if (slot < 0)
            return;
        LaneRec& L = g_lanes[slot / MAX_BOTS];
        std::lock_guard<std::mutex> lk(L.mx);
        if (!L.active)
            return;
        BotRec& b = L.bots[slot % MAX_BOTS];
        uint64 now = NowMs();
        if (b.pendDispelSpell == info->Id)
            b.pendDispelSpell = 0;
        if (spell->IsTriggered())
            return;
        b.lastCastMs = now;
        if (info->IsAutoRepeatRangedSpell())
        {
            ++b.autoRepeat;
            return;
        }
        bool byPet = caster->GetGUID() != b.guid;
        uint32 first = FirstRank(info);
        ++b.casts[first];
        ++b.castsTotal;
        if (byPet)
            b.petCast.insert(first);

        if (g_castLog && b.events.size() < MAX_EVENTS)
        {
            Unit* t = spell->m_targets.GetUnitTarget();
            uint8 kind = TargetKindOf(t, caster, slot, L, spell);
            b.events.push_back({uint32(now - L.startMs), info->Id, byPet, kind, t ? t->GetName() : std::string()});
        }

        if (info->HasEffect(SPELL_EFFECT_INTERRUPT_CAST))
        {
            ++b.intCasts;
            // consume the CanPrepare snapshot of this very cast (same caster + spell, recent)
            if (b.pendIntSpell == info->Id && b.pendIntCaster == caster->GetGUID() && b.pendIntCasting &&
                now - b.pendIntMs < 5000)
                ++b.intLanded;
            b.pendIntSpell = 0;
            b.pendIntCaster.Clear();
            b.pendIntCasting = false;
        }
        if (IsDispelSpell(info))
            ++b.dispelCasts;
        if (g_defensive.count(first))
        {
            ++b.defs[first];
            ++b.defTotal;
        }
        if (info->Id == SPELL_MEDALLION || info->Id == SPELL_EMFH || info->Id == SPELL_WOTF)
        {
            ++b.trinkets;
            uint32 streak = b.ccStreakStart && now > b.ccStreakStart ? uint32(now - b.ccStreakStart) : 0;
            b.trinketCcMs.push_back(streak);
            if (streak)
                ++b.trinketInCc;
            if (streak >= LONG_CC_MS)
            {
                ++b.trinketInLongCc;
                if (!b.streakLong) // crossed 2 s since the last sample: count the episode here
                {
                    b.streakLong = true;
                    ++b.longCc;
                    ++b.longCcReady; // it was just used, so it was ready
                }
            }
        }
    }
};

class BotTacticsTelemetryUnit : public UnitScript
{
public:
    BotTacticsTelemetryUnit()
        : UnitScript("BotTacticsTelemetryUnit", true, {UNITHOOK_ON_DAMAGE, UNITHOOK_ON_AURA_APPLY, UNITHOOK_ON_AURA_REMOVE})
    {
    }

    // Damage into an enemy under breakable CC that the attacker's own team applied.
    void OnDamage(Unit* attacker, Unit* victim, uint32& damage) override
    {
        if (!g_live.load(std::memory_order_relaxed) || !damage || !attacker || !victim)
            return;
        int vs = SlotOf(victim);
        if (vs < 0)
            return;
        int as = SlotOf(attacker);
        if (as < 0 || as / int(MAX_BOTS) != vs / int(MAX_BOTS))
            return;
        LaneRec& L = g_lanes[as / MAX_BOTS];
        std::lock_guard<std::mutex> lk(L.mx);
        if (!L.active)
            return;
        BotRec& ab = L.bots[as % MAX_BOTS];
        if (L.bots[vs % MAX_BOTS].side == ab.side)
            return;
        for (AuraType type : {SPELL_AURA_MOD_CONFUSE, SPELL_AURA_MOD_FEAR, SPELL_AURA_MOD_STUN, SPELL_AURA_TRANSFORM})
        {
            for (AuraEffect const* eff : victim->GetAuraEffectsByType(type))
            {
                Aura const* aura = eff->GetBase();
                SpellInfo const* si = aura->GetSpellInfo();
                if (!(si->GetAllEffectsMechanicMask() & LOC_MASK))
                    continue;
                bool breakable = (si->AuraInterruptFlags & AURA_INTERRUPT_FLAG_TAKE_DAMAGE) || type == SPELL_AURA_MOD_FEAR;
                if (!breakable)
                    continue;
                int cs = SlotOfRaw(aura->GetCasterGUID().GetRawValue());
                if (cs < 0)
                    if (Unit* c = aura->GetCaster())
                        cs = SlotOf(c);
                if (cs < 0 || cs / int(MAX_BOTS) != as / int(MAX_BOTS) || L.bots[cs % MAX_BOTS].side != ab.side)
                    continue;
                ab.ccBreakDmg += damage;
                uintptr_t key = reinterpret_cast<uintptr_t>(aura);
                if (key != ab.lastBreakAura)
                {
                    ab.lastBreakAura = key;
                    ++(cs == as ? ab.ccBreakSelf : ab.ccBreakTeam);
                }
                return;
            }
        }
    }

    // CC applied by a bench bot (or its pet) to an enemy bench bot (or pet).
    void OnAuraApply(Unit* unit, Aura* aura) override
    {
        if (!g_live.load(std::memory_order_relaxed) || !unit || !aura)
            return;
        uint64 mm = aura->GetSpellInfo()->GetAllEffectsMechanicMask() & CC_MASK;
        if (!mm)
            return;
        int vs = SlotOf(unit);
        if (vs < 0)
            return;
        int cs = SlotOfRaw(aura->GetCasterGUID().GetRawValue());
        if (cs < 0)
            if (Unit* c = aura->GetCaster())
                cs = SlotOf(c);
        if (cs < 0 || cs / int(MAX_BOTS) != vs / int(MAX_BOTS))
            return;
        LaneRec& L = g_lanes[cs / MAX_BOTS];
        std::lock_guard<std::mutex> lk(L.mx);
        if (!L.active)
            return;
        BotRec& b = L.bots[cs % MAX_BOTS];
        if (L.bots[vs % MAX_BOTS].side == b.side)
            return;
        ++b.ccApplied;
        for (uint32 m = 0; m < MAX_MECHANIC; ++m)
            if (mm & (1ULL << m))
                ++b.ccByMech[m];
    }

    // Dispel / purge / spellsteal removals, attributed to the lane's bot with a dispel in flight.
    void OnAuraRemove(Unit* unit, AuraApplication* aurApp, AuraRemoveMode mode) override
    {
        if (mode != AURA_REMOVE_BY_ENEMY_SPELL || !g_live.load(std::memory_order_relaxed) || !unit || !aurApp)
            return;
        int us = SlotOf(unit);
        if (us < 0)
            return;
        LaneRec& L = g_lanes[us / MAX_BOTS];
        std::lock_guard<std::mutex> lk(L.mx);
        if (!L.active)
            return;
        uint64 now = NowMs();
        BotRec* d = nullptr;
        for (uint32 i = 0; i < L.n; ++i)
        {
            BotRec& b = L.bots[i];
            if (b.pendDispelSpell && now - b.pendDispelMs < 3000 && (!d || b.pendDispelMs > d->pendDispelMs))
                d = &b;
        }
        if (!d)
            return;
        bool ally = L.bots[us % MAX_BOTS].side == d->side;
        if (ally && !aurApp->IsPositive())
            ++d->dispels;
        else if (!ally && aurApp->IsPositive())
            ++d->purges;
    }
};

class BotTacticsTelemetryPlayer : public PlayerScript
{
public:
    BotTacticsTelemetryPlayer() : PlayerScript("BotTacticsTelemetryPlayer", {PLAYERHOOK_ON_PLAYER_JUST_DIED}) {}

    void OnPlayerJustDied(Player* player) override
    {
        if (!g_live.load(std::memory_order_relaxed) || !player)
            return;
        int slot = SlotOfRaw(player->GetGUID().GetRawValue());
        if (slot < 0)
            return;
        LaneRec& L = g_lanes[slot / MAX_BOTS];
        std::lock_guard<std::mutex> lk(L.mx);
        if (!L.active)
            return;
        BotRec& b = L.bots[slot % MAX_BOTS];
        ++b.deaths;
        b.ccStreakStart = 0;
        b.streakLong = false;
        uint64 now = NowMs();
        std::string partners;
        for (uint32 i = 0; i < L.n; ++i)
        {
            BotRec& o = L.bots[i];
            if (&o == &b || o.side != b.side)
                continue;
            Player* q = ObjectAccessor::GetPlayer(*player, o.guid);
            uint32 hp = q && q->IsAlive() ? uint32(q->GetHealthPct()) : 0;
            partners += (partners.empty() ? "" : "/") + std::to_string(hp);
            b.partnerHpSum += hp;
            ++b.partnerHpN;
            if (q && q->IsAlive())
                o.ownHpAtPartnerDeath.push_back(hp);
        }
        b.deathInfo.push_back(std::to_string((now - L.startMs) / 1000) + "s:" + (partners.empty() ? "-" : partners));
    }
};

void AddSC_bot_tactics_pvp_telemetry()
{
    new BotTacticsTelemetryWorld();
    new BotTacticsTelemetrySpell();
    new BotTacticsTelemetryUnit();
    new BotTacticsTelemetryPlayer();
}

// Fight recorder (FightRecorder.h): compiled in this translation unit, no CMake re-configure needed.
#include "FightRecorderImpl.h"
