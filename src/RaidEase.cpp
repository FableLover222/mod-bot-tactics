/*
 * mod-bot-tactics - raid ease (owner request 2026-11-23/24): every WotLK raid up to ICC winnable by a bot raid
 * ("zerg with loot"); boss health and melee stay, the mechanics that kill a raid that does not play them are cut.
 *
 *   SpellDamagePct   spell and periodic damage a raid creature (not a player-controlled unit) does to a player or a
 *                    player's pet is cut to this percent. A few player self-casts that are really boss mechanics
 *                    (ScaleAlwaysSpells: Web Wrap, Asphyxiation, Backlash, Mana Detonation, Gastric Explosion,
 *                    Pact of the Darkfallen) are cut too.
 *   BlockKillers     in raid maps a creature cannot start a spell that instantly kills a player, charms / possesses
 *                    (mind control) or is a "Berserk" hard enrage.
 *   BlockSpells      creature spells blocked by id (any difficulty variant of the id), BlockSpellNames by exact name:
 *                    mechanics that need a player action bots do not do (Four Horsemen marks damage, Sartharion's
 *                    drake immunities, Twin's Pact, Ice Tomb, Unchained Magic, ...). Defaults below; config overrides.
 *   BossDieAt        "entry:pct" - the boss dies when a hit takes it to pct% (vehicle / platform phases). A trailing
 *                    '!' kills it on the next tick through Unit::Kill (bosses whose script refuses lethal damage);
 *                    the player damage requirement is waived so the loot stays.
 *   Thaddius pair    the hit that would kill Stalagg also kills Feugen and the other way round (no 5 s sync needed).
 *   ICC              Gunship Battle: won after GunshipSeconds in progress (the enemy ship's death handler runs);
 *                    Valithria: healed to full after ValithriaSeconds in progress (her script completes the fight).
 *   Ulduar           Yogg-Saron phase one: ended after YoggPhase1Seconds (a guardian "hits" Sara, her script goes on).
 *                    LeviathanHealthPct (0 / 100 = off): every player-side hit on Flame Leviathan counts 100/pct
 *                    times, as if his health were pct% (20: the 10-man 23.0M plays like 4.6M). Lets a raid kill him
 *                    on foot (bots board the vehicles only after a real player who is their master boards one).
 * Config (mod_bot_tactics.conf, BotTactics.RaidEase.*). Reloadable with .reload config.
 */

#include "Config.h"
#include "Creature.h"
#include "CreatureAI.h"
#include "InstanceScript.h"
#include "Log.h"
#include "Map.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "Playerbots.h"
#include "ScriptMgr.h"
#include "Spell.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "Transport.h"
#include "Unit.h"
#include <algorithm>
#include <list>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace
{
    struct DieAt
    {
        uint32 pct = 0;
        bool deferred = false;
    };

    struct RaidEaseConfig
    {
        bool enable = false;
        uint32 spellDamagePct = 100;
        uint32 hitCapPct = 0;         // one trash hit / spell hit may take at most this percent of max health
        uint32 meleeNonTankPct = 100;  // auto-attacks (boss and trash) on players that are not tanks, percent
        bool blockKillers = false;
        std::unordered_set<uint32> blockIds;       // spell ids
        std::unordered_set<uint32> blockDiffIds;   // SpellDifficulty ids of the blocked spells (10/25 N/H variants)
        std::unordered_set<std::string> blockNames;
        std::unordered_set<uint32> blockAny;       // blocked from any caster
        std::unordered_set<uint32> scaleAlways;
        std::unordered_map<uint32, DieAt> dieAt;
        std::unordered_map<uint32, uint32> tankMeleePct;  // BossTankMeleePct: boss entry -> % of its melee on tanks
        bool thaddiusPair = false;
        uint32 gunshipSeconds = 0;
        uint32 valithriaSeconds = 0;
        uint32 yoggP1Seconds = 0;
        uint32 onyxiaAirSeconds = 0;
        uint32 leviathanHealthPct = 0;  // 0 / 100 = off
        bool leviathanSkipGauntlet = false;
    };
    RaidEaseConfig g_Re;
    // The difficulty variants are looked up on first use: the first config load runs before the spell data is loaded.
    std::once_flag* g_diffOnce = new std::once_flag();

    // Default lists (see the raid reviews in E:\WoW\build\RAID_EASE.md).
    constexpr char const* DEF_BLOCK_IDS =
        "28836,"                                            // Four Horsemen: Mark damage
        "28798,54100,"                                      // Faerlina: Frenzy
        "28371,54427,"                                      // Gluth: Enrage (tank hit speed; melee is not cut)
        "28524,"                                            // Sapphiron: Frost Explosion (ice block LoS breath)
        "28433,"                                            // Naxx trash: Living Poison Explode (Construct corridor)
        "28157,54364,28158,54362,"                          // Grobbulus: Slime Spray (no Fallout Slimes) / Poison Cloud aura
        "71088,"                                            // ICC trash: Pustulating Horror Blight Bomb (28k blast)
        "71123,"                                            // ICC Stinky / Precious: Decimate (everyone to 15% health)
        "70460,"                                            // ICC Frost Freeze Trap: Coldflame Jets (10k every 0.25 s)
        "58766,57835,57935,58835,"                          // Sartharion: drake / Shadron immunities, Twilight Torment
        "65875,67303,67304,67305,65876,67306,67307,67308,"  // Twin Val'kyr: Twin's Pact
        "26662,47008,64238,"                                // Berserk ids (also blocked by name)
        "61968,"                                            // Hodir: Flash Freeze
        "62692,"                                            // Vezax: Aura of Despair (raid mana regen)
        "64166,"                                            // Yogg-Saron: Extinguish All Life (P1 timer)
        "62393,62560,"                                      // Thorim: Lightning Destruction orb, Berserk Friends
        "64473";                                            // Ignis: Strength of the Creator stacks
    // Blocked whoever casts them (scripts make the player cast them on himself).
    // Hodir Biting Cold damage, Vezax Aura of Despair follow-up, Thaddius Positive / Negative Charge damage (players
    // cast these, so the creature-only block list does not catch them)
    constexpr char const* DEF_BLOCK_ANY = "62188,64848,28062,28085";
    constexpr char const* DEF_BLOCK_NAMES = "Ice Tomb,Frost Beacon,Unchained Magic";  // Sindragosa
    constexpr char const* DEF_SCALE_ALWAYS =
        "28622,71665,69770,64125,64126,63803,"  // Web Wrap, Asphyxiation, Backlash, Squeeze, Brain Link
        "27820,"                                // Kel'Thuzad: Mana Detonation (the victim casts it on himself)
        "72227,72228,72229,72230,"              // Festergut: Gastric Explosion (the tank casts it at 10 stacks)
        "71341,"                                // Blood-Queen: Pact of the Darkfallen damage (cast by the player)
        "64747,64863";                          // Ulduar Clockwork Sapper: Energy Sap blast (the victim casts it)
    constexpr char const* DEF_DIE_AT = "28859:50,36597:72!,32871:40";  // Malygos, the Lich King, Algalon (special)

    constexpr uint32 NPC_STALAGG = 15929, NPC_FEUGEN = 15930;
    constexpr uint32 NPC_ALGALON = 32871;
    constexpr uint32 RE_MAP_ULDUAR = 603;
    constexpr uint32 NPC_LEVIATHAN_10 = 33113, NPC_LEVIATHAN_25 = 34003;
    constexpr uint32 RE_BOSS_LEVIATHAN = 0;  // Ulduar boss state index
    // The Formation Grounds gauntlet: 449 static Steelforged Defenders, the generators and the defenders they keep
    // summoning (instance_ulduar.cpp clears them only once Leviathan is DONE). Made for vehicle AoE.
    std::vector<uint32> const RE_LEVIATHAN_GAUNTLET = {33236, 33571, 33572};
    constexpr uint32 NPC_RAZORSCALE = 33186, NPC_SARA = 33134, NPC_YOGG_BRAIN = 33890;
    constexpr uint32 ULDUAR_DATA_BRANN_EASY_MODE = 802;          // all four Leviathan towers down (no hard mode)
    constexpr int32 RAZORSCALE_ACTION_GROUND = 2, YOGG_ACTION_BRAIN_DAMAGED = -8;
    constexpr uint32 RAZORSCALE_AURA_STUNNED = 62794;
    constexpr uint32 RE_NPC_YOGG_BODY = 33288, RE_NPC_YOGG_GUARDIAN = 33136;  // Yogg (phase 2+), Guardian of Yogg
    constexpr uint32 RE_BOSS_YOGG = 12;                                       // Ulduar boss state index
    constexpr uint32 RE_MAP_ICC = 631;
    constexpr uint32 RE_MAP_NAXX = 533;
    constexpr uint32 RE_MAP_ONYXIA = 249, RE_NPC_ONYXIA = 10184;
    constexpr uint32 NPC_LOATHEB = 16011, SPELL_FUNGAL_CREEP = 29232;  // the spore's death buff: +50% crit
    constexpr uint32 RE_NPC_GLUTH = 15932, RE_NPC_ZOMBIE_CHOW = 16360;
    constexpr uint32 ICC_STATE_GUNSHIP = 2, ICC_STATE_VALITHRIA = 10;
    constexpr uint32 NPC_SKYBREAKER = 37540, NPC_ORGRIMS_HAMMER = 37215, NPC_VALITHRIA = 36789;
    constexpr uint32 GO_SKYBREAKER_H = 201811, GO_ORGRIMS_HAMMER_A = 201581;  // the ENEMY ship transports

    std::vector<std::string> Split(std::string const& s)
    {
        std::vector<std::string> out;
        std::stringstream ss(s);
        std::string item;
        while (std::getline(ss, item, ','))
        {
            size_t a = item.find_first_not_of(" \t"), b = item.find_last_not_of(" \t");
            if (a != std::string::npos)
                out.push_back(item.substr(a, b - a + 1));
        }
        return out;
    }

    void LoadRaidEaseConfig()
    {
        RaidEaseConfig c;
        c.enable = sConfigMgr->GetOption<bool>("BotTactics.RaidEase.Enable", false);
        c.spellDamagePct = std::min<uint32>(100, sConfigMgr->GetOption<uint32>("BotTactics.RaidEase.SpellDamagePct", 20));
        c.hitCapPct = std::min<uint32>(
            100, sConfigMgr->GetOption<uint32>("BotTactics.RaidEase.TrashHitCapPct", 35));
        c.meleeNonTankPct = std::clamp<uint32>(
            sConfigMgr->GetOption<uint32>("BotTactics.RaidEase.MeleeNonTankPct", 30), 1, 100);
        c.blockKillers = sConfigMgr->GetOption<bool>("BotTactics.RaidEase.BlockKillers", true);
        for (std::string const& s : Split(sConfigMgr->GetOption<std::string>("BotTactics.RaidEase.BlockSpells", DEF_BLOCK_IDS)))
            if (uint32 id = uint32(std::strtoul(s.c_str(), nullptr, 10)))
            {
                c.blockIds.insert(id);
            }
        for (std::string const& s : Split(sConfigMgr->GetOption<std::string>("BotTactics.RaidEase.BlockSpellNames", DEF_BLOCK_NAMES)))
            c.blockNames.insert(s);
        for (std::string const& s : Split(sConfigMgr->GetOption<std::string>("BotTactics.RaidEase.BlockAnyCaster", DEF_BLOCK_ANY)))
            if (uint32 id = uint32(std::strtoul(s.c_str(), nullptr, 10)))
                c.blockAny.insert(id);
        for (std::string const& s : Split(sConfigMgr->GetOption<std::string>("BotTactics.RaidEase.ScaleAlwaysSpells", DEF_SCALE_ALWAYS)))
            if (uint32 id = uint32(std::strtoul(s.c_str(), nullptr, 10)))
                c.scaleAlways.insert(id);
        // BossDieAt; the old MalygosSkip = 0 drops Malygos from the list.
        bool const malygos = sConfigMgr->GetOption<bool>("BotTactics.RaidEase.MalygosSkip", true);
        for (std::string const& s : Split(sConfigMgr->GetOption<std::string>("BotTactics.RaidEase.BossDieAt", DEF_DIE_AT)))
        {
            size_t colon = s.find(':');
            if (colon == std::string::npos)
                continue;
            uint32 entry = uint32(std::strtoul(s.substr(0, colon).c_str(), nullptr, 10));
            DieAt d;
            d.pct = std::min<uint32>(99, uint32(std::strtoul(s.substr(colon + 1).c_str(), nullptr, 10)));
            d.deferred = s.back() == '!';
            if (entry && d.pct && (malygos || entry != 28859))
                c.dieAt[entry] = d;
        }
        c.thaddiusPair = sConfigMgr->GetOption<bool>("BotTactics.RaidEase.ThaddiusPair", true);
        c.gunshipSeconds = sConfigMgr->GetOption<uint32>("BotTactics.RaidEase.GunshipSeconds", 50);
        c.valithriaSeconds = sConfigMgr->GetOption<uint32>("BotTactics.RaidEase.ValithriaSeconds", 20);
        c.yoggP1Seconds = sConfigMgr->GetOption<uint32>("BotTactics.RaidEase.YoggPhase1Seconds", 240);
        c.onyxiaAirSeconds = sConfigMgr->GetOption<uint32>("BotTactics.RaidEase.OnyxiaAirSeconds", 90);
        c.leviathanHealthPct =
            std::min<uint32>(100, sConfigMgr->GetOption<uint32>("BotTactics.RaidEase.LeviathanHealthPct", 0));
        c.leviathanSkipGauntlet = sConfigMgr->GetOption<bool>("BotTactics.RaidEase.LeviathanSkipGauntlet", false);
        // BossTankMeleePct = "entry:pct,..." (owner 2026-11-25 Algalon 25: the bot tank died 54 s into the pull with
        // 250k heals on it, 14k average swings, up to 47k; then Algalon walked through the raid)
        for (std::string const& s : Split(sConfigMgr->GetOption<std::string>("BotTactics.RaidEase.BossTankMeleePct", "")))
        {
            size_t colon = s.find(':');
            if (colon == std::string::npos)
                continue;
            uint32 entry = uint32(std::strtoul(s.substr(0, colon).c_str(), nullptr, 10));
            uint32 pct = std::min<uint32>(100, uint32(std::strtoul(s.substr(colon + 1).c_str(), nullptr, 10)));
            if (entry && pct)
                c.tankMeleePct[entry] = pct;
        }
        g_Re = std::move(c);
        g_diffOnce = new std::once_flag();  // recompute the variants for the new list (old flag leaked on purpose)
        LOG_INFO("server.loading", "[RaidEase] Enable={} SpellDamagePct={} TrashHitCapPct={} MeleeNonTankPct={} BlockKillers={} blockIds={} blockNames={} "
            "dieAt={} ThaddiusPair={} GunshipSeconds={} ValithriaSeconds={} YoggPhase1Seconds={} LeviathanHealthPct={} "
            "LeviathanSkipGauntlet={}",
            g_Re.enable ? 1 : 0,
            g_Re.spellDamagePct, g_Re.hitCapPct, g_Re.meleeNonTankPct,
            g_Re.blockKillers ? 1 : 0, g_Re.blockIds.size(), g_Re.blockNames.size(), g_Re.dieAt.size(),
            g_Re.thaddiusPair ? 1 : 0, g_Re.gunshipSeconds, g_Re.valithriaSeconds, g_Re.yoggP1Seconds,
            g_Re.leviathanHealthPct, g_Re.leviathanSkipGauntlet ? 1 : 0);
    }

    bool InRaid(Unit const* u)
    {
        Map* map = u ? u->GetMap() : nullptr;
        return map && map->IsRaid();
    }

    // A player, or a unit a player controls (pet, guardian, charmed).
    bool IsPlayerSide(Unit const* u) { return u && (u->IsPlayer() || u->IsControlledByPlayer()); }

    // Damage from the raid's side: a creature not controlled by a player, or no caster any more (a periodic aura
    // whose caster despawned, e.g. a cloud).
    bool IsRaidSource(Unit const* attacker) { return !attacker || !IsPlayerSide(attacker); }

    constexpr uint32 RE_RANK_WORLDBOSS = 3;

    // A raid creature that is not a boss (trash, mini-bosses, adds). Bosses keep their full hits.
    bool IsRaidTrash(Unit const* u)
    {
        Creature const* c = u ? u->ToCreature() : nullptr;
        if (!c || IsPlayerSide(c) || !InRaid(c))
            return false;
        return !c->isWorldBoss() && !c->IsDungeonBoss() && c->GetCreatureTemplate()->rank < RE_RANK_WORLDBOSS;
    }

    // One hit of trash may not take more than TrashHitCapPct of the victim's maximum health.
    void CapHit(Unit const* target, uint32& damage)
    {
        if (!g_Re.hitCapPct)
            return;
        uint32 const cap = std::max<uint32>(1, target->CountPctFromMaxHealth(int32(g_Re.hitCapPct)));
        damage = std::min(damage, cap);
    }

    void Scale(Unit* target, Unit* attacker, uint32& damage, SpellInfo const* spellInfo)
    {
        if (!g_Re.enable || !damage || !IsPlayerSide(target) || !InRaid(target))
            return;
        bool const always = spellInfo && g_Re.scaleAlways.count(spellInfo->Id);
        if (!always && !IsRaidSource(attacker))
            return;
        if (g_Re.spellDamagePct < 100)
            damage = std::max<uint32>(1, damage * g_Re.spellDamagePct / 100);
        if (IsRaidTrash(attacker))
            CapHit(target, damage);
    }

    // unitTarget: the spell's explicit unit target. An instant kill is only blocked when it is aimed at a player's side:
    // encounter scripts also use instakill on their own adds (e.g. a tesla overload) and must keep working.
    bool IsKiller(SpellInfo const* spellInfo, Unit const* unitTarget)
    {
        for (uint8 i = 0; i < MAX_SPELL_EFFECTS; ++i)
        {
            SpellEffectInfo const& eff = spellInfo->Effects[i];
            if (eff.Effect == SPELL_EFFECT_INSTAKILL && eff.TargetA.GetTarget() != TARGET_UNIT_CASTER &&
                IsPlayerSide(unitTarget))
                return true;
            if (eff.Effect == SPELL_EFFECT_APPLY_AURA &&
                (eff.ApplyAuraName == SPELL_AURA_MOD_CHARM || eff.ApplyAuraName == SPELL_AURA_MOD_POSSESS ||
                 eff.ApplyAuraName == SPELL_AURA_AOE_CHARM))
                return true;
        }
        char const* name = spellInfo->SpellName[0];
        return name && std::string_view(name) == "Berserk";
    }

    bool IsListed(SpellInfo const* spellInfo)
    {
        std::call_once(*g_diffOnce, []()
        {
            for (uint32 id : g_Re.blockIds)
                if (uint32 diff = sSpellMgr->GetSpellDifficultyId(id))
                    g_Re.blockDiffIds.insert(diff);
        });
        if (g_Re.blockIds.count(spellInfo->Id))
            return true;
        if (uint32 diff = sSpellMgr->GetSpellDifficultyId(spellInfo->Id); diff && g_Re.blockDiffIds.count(diff))
            return true;
        char const* name = spellInfo->SpellName[0];
        return name && g_Re.blockNames.count(name);
    }

    // per instance: when the watched encounter state was first seen IN_PROGRESS (ms), and whether it was handled
    struct IccWatch
    {
        uint32 gunshipSince = 0, valithriaSince = 0;
        bool gunshipDone = false, valithriaDone = false;
        // Ulduar
        bool leviathanEasy = false;
        uint32 razorscaleAirMs = 0;
        uint32 yoggBrainMs = 0;
        bool yoggNudged = false;
        uint32 yoggP1Ms = 0;
        bool yoggP1Nudged = false;
        // Onyxia
        uint32 onyxiaAirMs = 0;
        bool onyxiaLanded = false;
        uint32 tick = 0;
    };
    std::mutex g_killLock;
    std::unordered_set<ObjectGuid> g_killPending;  // deferred BossDieAt kills scheduled, not run yet
    std::mutex g_iccLock;
    std::unordered_map<uint32, IccWatch> g_icc;  // instance id -> state

    Player* AnyAlivePlayer(Map* map)
    {
        for (auto const& ref : map->GetPlayers())
            if (Player* p = ref.GetSource(); p && p->IsAlive() && p->IsInWorld())
                return p;
        return nullptr;
    }
}

class RaidEaseUnitScript : public UnitScript
{
public:
    RaidEaseUnitScript() : UnitScript("bot_tactics_raid_ease_unit") {}

    void ModifySpellDamageTaken(Unit* target, Unit* attacker, int32& damage, SpellInfo const* spellInfo) override
    {
        if (damage <= 0)
            return;
        uint32 d = uint32(damage);
        Scale(target, attacker, d, spellInfo);
        damage = int32(d);
    }

    void ModifyPeriodicDamageAurasTick(Unit* target, Unit* attacker, uint32& damage, SpellInfo const* spellInfo) override
    {
        Scale(target, attacker, damage, spellInfo);
    }

    // Boss and trash auto-attacks on anyone who is not a tank (by spec) are cut to MeleeNonTankPct: a bot that
    // is not holding aggro dies to one swing (Anub'Rekhan 23k, Maexxna 35k in two). Pets count as non-tanks.
    void ModifyMeleeDamage(Unit* target, Unit* attacker, uint32& damage) override
    {
        if (!g_Re.enable || !damage || !IsPlayerSide(target) || !InRaid(target))
            return;
        if (g_Re.meleeNonTankPct < 100 && IsRaidSource(attacker))
        {
            Player* p = target->ToPlayer();
            if (!p || !PlayerbotAI::IsTank(p, true))
                damage = std::max<uint32>(1, damage * g_Re.meleeNonTankPct / 100);
        }
        if (!g_Re.tankMeleePct.empty() && attacker && attacker->IsCreature())
        {
            auto it = g_Re.tankMeleePct.find(attacker->GetEntry());
            Player* p = target->ToPlayer();
            if (it != g_Re.tankMeleePct.end() && p && PlayerbotAI::IsTank(p, true))
                damage = std::max<uint32>(1, damage * it->second / 100);
        }
        if (IsRaidTrash(attacker))
            CapHit(target, damage);
    }

    // Runs before the boss AI's DamageTaken.
    uint32 DealDamage(Unit* attacker, Unit* victim, uint32 damage, DamageEffectType damagetype) override
    {
        // Damage of a spell cast by an ownerless gameobject (Heigan's / Onyxia's fissure traps) is dealt with no
        // attacker and never reaches ModifySpellDamageTaken (Spell.cpp "pure gameobject cast"): cut it here.
        if (g_Re.enable && !attacker && damage && damagetype == SPELL_DIRECT_DAMAGE && IsPlayerSide(victim))
        {
            uint32 d = damage;
            Scale(victim, nullptr, d, nullptr);
            return d;
        }
        if (!g_Re.enable || !victim || !victim->IsCreature() || !damage)
            return damage;
        uint32 const entry = victim->GetEntry();

        // Thaddius: the lethal hit on one add also kills the other (both then take their normal feign-death route).
        if (g_Re.thaddiusPair && (entry == NPC_STALAGG || entry == NPC_FEUGEN) && damage >= victim->GetHealth())
        {
            static thread_local bool inPair = false;
            if (!inPair)
                if (Creature* other = victim->FindNearestCreature(entry == NPC_STALAGG ? NPC_FEUGEN : NPC_STALAGG, 250.0f))
                    if (other->IsAlive() && !other->HasUnitFlag(UNIT_FLAG_NOT_SELECTABLE))
                    {
                        inPair = true;
                        Unit::DealDamage(attacker, other, other->GetHealth());
                        inPair = false;
                    }
            return damage;
        }

        // Flame Leviathan plays as if he had LeviathanHealthPct of his health: a player-side hit (on foot or from a
        // vehicle) counts 100/pct times, capped at his current health so the killing blow stays an ordinary one.
        if ((entry == NPC_LEVIATHAN_10 || entry == NPC_LEVIATHAN_25) && g_Re.leviathanHealthPct &&
            g_Re.leviathanHealthPct < 100 && attacker && IsPlayerSide(attacker))
        {
            uint64 const scaled = uint64(damage) * 100 / g_Re.leviathanHealthPct;
            damage = uint32(std::min<uint64>(scaled, victim->GetHealth()));
        }

        auto it = g_Re.dieAt.find(entry);
        if (it == g_Re.dieAt.end())
            return damage;
        uint32 const health = victim->GetHealth();
        uint32 const at = uint32(victim->CountPctFromMaxHealth(int32(it->second.pct)));
        if (health <= damage || health - damage > at)
            return damage;
        // Algalon only wins through his own script: a hit to 1% sets his phase two, the next one the "fight won" branch
        // (a plain lethal hit would kill him without the outro, chest or DONE).
        if (entry == NPC_ALGALON)
            return health > uint32(victim->CountPctFromMaxHealth(1)) ? health - uint32(victim->CountPctFromMaxHealth(1)) : damage;
        if (!it->second.deferred)
            return health;  // lethal now

        // The script refuses lethal damage (e.g. the Lich King clamps it): kill it on the next tick, the way its own
        // death event does, with the player-damage requirement waived so the loot stays.
        Creature* boss = victim->ToCreature();
        ObjectGuid const guid = boss->GetGUID();
        bool first = false;
        {
            std::lock_guard<std::mutex> lock(g_killLock);
            first = g_killPending.insert(guid).second;
        }
        if (first && !boss->HasUnitState(UNIT_STATE_EVADE))
        {
            boss->m_Events.AddEventAtOffset([boss, guid]()
            {
                {
                    std::lock_guard<std::mutex> lock(g_killLock);
                    g_killPending.erase(guid);
                }
                if (!boss->IsAlive())
                    return;
                boss->LowerPlayerDamageReq(boss->GetMaxHealth());
                Unit::Kill(boss, boss);
            }, 1ms);
            LOG_INFO("module", "[RaidEase] {} ({}) killed at {}% ({})", boss->GetName(), entry, it->second.pct,
                guid.ToString());
        }
        return std::min(damage, health - 1);
    }
};

class RaidEaseSpellScript : public AllSpellScript
{
public:
    RaidEaseSpellScript() : AllSpellScript("bot_tactics_raid_ease_spell", { ALLSPELLHOOK_CAN_PREPARE }) {}

    bool CanPrepare(Spell* spell, SpellCastTargets const* targets, AuraEffect const* /*triggeredByAura*/) override
    {
        if (!g_Re.enable || !spell)
            return true;
        // Mechanics a script makes the player cast on himself (Hodir Biting Cold, ...): blocked from anyone in a raid.
        if (g_Re.blockAny.count(spell->GetSpellInfo()->Id) && spell->GetCaster() && spell->GetCaster()->GetMap() &&
            spell->GetCaster()->GetMap()->IsRaid())
            return false;
        Unit* caster = spell->GetCaster() ? spell->GetCaster()->ToUnit() : nullptr;
        if (!caster || !caster->IsCreature() || IsPlayerSide(caster) || !InRaid(caster))
            return true;
        SpellInfo const* si = spell->GetSpellInfo();
        bool const block = IsListed(si) || (g_Re.blockKillers && IsKiller(si, targets ? targets->GetUnitTarget() : nullptr));
        if (block)
            LOG_DEBUG("module", "[RaidEase] blocked {} ({}) from {}", si->Id, si->SpellName[0], caster->GetName());
        return !block;
    }
};

// ICC encounters bots cannot play at all: the Gunship Battle (cannons, boarding) and Valithria (heal her to full).
class RaidEaseMapScript : public AllMapScript
{
public:
    RaidEaseMapScript() : AllMapScript("bot_tactics_raid_ease_map", { ALLMAPHOOK_ON_MAP_UPDATE }) {}

    // Ulduar: Leviathan without tower hard mode; Razorscale brought down (bots do not use the harpoons); Yogg-Saron's
    // phase two (illusions, tentacles, Brain) skipped after a while. Called once a second.
    static void UlduarUpdate(Map* map, InstanceScript* inst, IccWatch& w, uint32 elapsed)
    {
        if (!w.leviathanEasy)
        {
            w.leviathanEasy = true;
            inst->SetData(ULDUAR_DATA_BRANN_EASY_MODE, 1);
            LOG_INFO("module", "[RaidEase] Ulduar {}: Leviathan towers down (easy mode)", map->GetInstanceId());
        }
        Player* p = AnyAlivePlayer(map);
        if (!p)
            return;

        // LeviathanSkipGauntlet: on foot the endless Steelforged Defenders stop a raid long before the boss (main bench
        // 2026-11-25: Dungeon Clear made 85 yd in 7 min, then wiped). Removed around every player until Leviathan is
        // DONE, the way the instance itself removes them after the kill (no respawn for 7 days).
        if (g_Re.leviathanSkipGauntlet && inst->GetBossState(RE_BOSS_LEVIATHAN) != DONE)
        {
            uint32 removed = 0;
            for (auto const& ref : map->GetPlayers())
                if (Player* pl = ref.GetSource(); pl && pl->IsInWorld())
                {
                    std::list<Creature*> gauntlet;
                    pl->GetCreatureListWithEntryInGrid(gauntlet, RE_LEVIATHAN_GAUNTLET, 200.0f);
                    for (Creature* c : gauntlet)
                        if (c->IsAlive())
                        {
                            c->DespawnOrUnsummon(0ms, 7_days);
                            ++removed;
                        }
                }
            if (removed)
                LOG_DEBUG("module", "[RaidEase] Ulduar {}: {} gauntlet creatures removed", map->GetInstanceId(), removed);
        }

        // Razorscale hovers out of reach until harpooned: land her every 30 s while she flies in combat.
        if (Creature* razor = p->FindNearestCreature(NPC_RAZORSCALE, 250.0f))
        {
            if (razor->IsInCombat() && razor->IsFlying() && !razor->HasAura(RAZORSCALE_AURA_STUNNED) && razor->IsAIEnabled)
            {
                w.razorscaleAirMs += elapsed;
                if (w.razorscaleAirMs >= 30000)
                {
                    w.razorscaleAirMs = 0;
                    razor->AI()->DoAction(RAZORSCALE_ACTION_GROUND);
                    LOG_INFO("module", "[RaidEase] Ulduar {}: Razorscale grounded", map->GetInstanceId());
                }
            }
            else
                w.razorscaleAirMs = 0;
        }

        // Yogg-Saron phase two: once the Brain is up, 50 s later the "Brain damaged" action starts phase three.
        if (Creature* brain = p->FindNearestCreature(NPC_YOGG_BRAIN, 400.0f))
        {
            w.yoggBrainMs += elapsed;
            if (!w.yoggNudged && w.yoggBrainMs >= 50000)
                if (Creature* sara = p->FindNearestCreature(NPC_SARA, 400.0f))
                    if (sara->IsAIEnabled)
                    {
                        w.yoggNudged = true;
                        sara->AI()->DoAction(YOGG_ACTION_BRAIN_DAMAGED);
                        LOG_INFO("module", "[RaidEase] Ulduar {}: Yogg-Saron phase two skipped", map->GetInstanceId());
                    }
            (void)brain;
        }
        else
        {
            w.yoggBrainMs = 0;
            w.yoggNudged = false;
        }

        // Yogg-Saron phase one: Sara only loses health to a hit from a Guardian of Yogg-Saron (its death nova), so a
        // raid that does not kill guardians next to her stalls here. After YoggPhase1Seconds a guardian "hits" her for
        // the rest of her health (her script then starts phase two). Needs a living guardian: clouds spawn them.
        if (g_Re.yoggP1Seconds && inst->GetBossState(RE_BOSS_YOGG) == IN_PROGRESS && !w.yoggP1Nudged &&
            !p->FindNearestCreature(RE_NPC_YOGG_BODY, 400.0f))
        {
            w.yoggP1Ms += elapsed;
            if (w.yoggP1Ms >= g_Re.yoggP1Seconds * 1000)
                if (Creature* sara = p->FindNearestCreature(NPC_SARA, 400.0f))
                    if (Creature* guardian = p->FindNearestCreature(RE_NPC_YOGG_GUARDIAN, 400.0f))
                    {
                        w.yoggP1Nudged = true;
                        LOG_INFO("module", "[RaidEase] Ulduar {}: Yogg-Saron phase one ended after {} s",
                            map->GetInstanceId(), w.yoggP1Ms / 1000);
                        Unit::DealDamage(guardian, sara, sara->GetHealth());
                    }
        }
        else if (inst->GetBossState(RE_BOSS_YOGG) != IN_PROGRESS)
        {
            w.yoggP1Ms = 0;
            w.yoggP1Nudged = false;
        }
    }

    // Naxxramas: Loatheb is a damage race won with the spores' Fungal Creep (+50% crit); bots only hit a spore that
    // walks into them. Everyone keeps Fungal Creep for the whole fight. Called once a second.
    static void NaxxUpdate(Map* map)
    {
        Player* p = AnyAlivePlayer(map);
        if (!p)
            return;

        // Gluth: the Zombie Chows come from SummonCreature (boss_gluth.cpp:199), no spell to block. They swarm the
        // raid and heal Gluth when he eats them; bots do not kite them. Removed as soon as they appear.
        if (Creature* gluth = p->FindNearestCreature(RE_NPC_GLUTH, 300.0f); gluth && gluth->IsInCombat())
        {
            std::list<Creature*> chows;
            p->GetCreatureListWithEntryInGrid(chows, RE_NPC_ZOMBIE_CHOW, 300.0f);
            for (Creature* chow : chows)
                if (chow->IsAlive())
                    chow->DespawnOrUnsummon();
        }

        Creature* loatheb = p->FindNearestCreature(NPC_LOATHEB, 300.0f);
        if (!loatheb || !loatheb->IsInCombat())
            return;
        for (auto const& ref : map->GetPlayers())
            if (Player* pl = ref.GetSource())
                if (pl->IsAlive() && !pl->HasAura(SPELL_FUNGAL_CREEP))
                    pl->AddAura(SPELL_FUNGAL_CREEP, pl);
    }

    void OnMapUpdate(Map* map, uint32 diff) override
    {
        if (!g_Re.enable || !map ||
            (map->GetId() != RE_MAP_ICC && map->GetId() != RE_MAP_ULDUAR && map->GetId() != RE_MAP_NAXX &&
             map->GetId() != RE_MAP_ONYXIA))
            return;
        // The hook also runs for the map's MapInstanced parent (instance id 0: MapInstanced::Update calls
        // Map::Update on itself). Map::ToInstanceMap() is a reinterpret_cast on IsDungeon(), so on the parent the
        // "InstanceScript" was garbage: the first Ulduar tick crashed in inst->SetData (main bench 2026-11-25 01:40,
        // live39 build). Naxx only survived because NaxxUpdate never touches inst.
        if (!map->GetInstanceId())
            return;
        InstanceMap* im = map->ToInstanceMap();
        InstanceScript* inst = im ? im->GetInstanceScript() : nullptr;
        if (!inst)
            return;

        std::lock_guard<std::mutex> lock(g_iccLock);
        IccWatch& w = g_icc[map->GetInstanceId()];
        w.tick += diff;
        if (w.tick < 1000)
            return;
        uint32 const elapsed = w.tick;
        w.tick = 0;

        if (map->GetId() == RE_MAP_NAXX)
        {
            NaxxUpdate(map);
            return;
        }
        if (map->GetId() == RE_MAP_ULDUAR)
        {
            UlduarUpdate(map, inst, w, elapsed);
            return;
        }
        // Onyxia's air phase (owner 2026-11-26): it ends only at 40% health and the 3.3 whelps respawn until then;
        // bots answer every whelp that engages them, so the raid put 5.1M into whelps and 0.19M into Onyxia in 2 min.
        // After OnyxiaAirSeconds airborne she is brought to 40% (her script lands her at the next Fireball point).
        if (map->GetId() == RE_MAP_ONYXIA)
        {
            Player* p = AnyAlivePlayer(map);
            Creature* ony = p ? p->FindNearestCreature(RE_NPC_ONYXIA, 300.0f) : nullptr;
            if (!ony || !ony->IsInCombat())
            {
                w.onyxiaAirMs = 0;
                w.onyxiaLanded = false;
                return;
            }
            if (g_Re.onyxiaAirSeconds && !w.onyxiaLanded && ony->IsFlying() && ony->GetHealthPct() > 40.0f)
            {
                w.onyxiaAirMs += elapsed;
                if (w.onyxiaAirMs >= g_Re.onyxiaAirSeconds * 1000)
                {
                    w.onyxiaLanded = true;
                    uint32 const target = uint32(ony->CountPctFromMaxHealth(39));
                    if (ony->GetHealth() > target)
                        Unit::DealDamage(p, ony, ony->GetHealth() - target);
                    LOG_INFO("module", "[RaidEase] Onyxia {}: air phase ended after {} s", map->GetInstanceId(),
                             w.onyxiaAirMs / 1000);
                }
            }
            return;
        }

        // Gunship Battle
        if (g_Re.gunshipSeconds && inst->GetBossState(ICC_STATE_GUNSHIP) == IN_PROGRESS && !w.gunshipDone)
        {
            w.gunshipSince += elapsed;
            if (w.gunshipSince >= g_Re.gunshipSeconds * 1000)
                if (Player* p = AnyAlivePlayer(map))
                    for (uint32 shipEntry : { NPC_SKYBREAKER, NPC_ORGRIMS_HAMMER })
                        if (Creature* ship = p->FindNearestCreature(shipEntry, 1000.0f))
                            if (ship->GetTransport() && (ship->GetTransport()->GetEntry() == GO_SKYBREAKER_H ||
                                                         ship->GetTransport()->GetEntry() == GO_ORGRIMS_HAMMER_A) &&
                                ship->IsAIEnabled)
                            {
                                w.gunshipDone = true;
                                LOG_INFO("module", "[RaidEase] ICC {}: Gunship Battle won after {} s", map->GetInstanceId(),
                                    w.gunshipSince / 1000);
                                ship->AI()->JustDied(nullptr);
                                break;
                            }
        }
        else if (inst->GetBossState(ICC_STATE_GUNSHIP) != IN_PROGRESS)
        {
            w.gunshipSince = 0;
            w.gunshipDone = false;
        }

        // Valithria Dreamwalker
        if (g_Re.valithriaSeconds && inst->GetBossState(ICC_STATE_VALITHRIA) == IN_PROGRESS && !w.valithriaDone)
        {
            w.valithriaSince += elapsed;
            if (w.valithriaSince >= g_Re.valithriaSeconds * 1000)
                if (Player* p = AnyAlivePlayer(map))
                    if (Creature* val = p->FindNearestCreature(NPC_VALITHRIA, 300.0f))
                    {
                        w.valithriaDone = true;
                        LOG_INFO("module", "[RaidEase] ICC {}: Valithria healed to full after {} s", map->GetInstanceId(),
                            w.valithriaSince / 1000);
                        Unit::DealHeal(p, val, val->GetMaxHealth());
                    }
        }
        else if (inst->GetBossState(ICC_STATE_VALITHRIA) != IN_PROGRESS)
        {
            w.valithriaSince = 0;
            w.valithriaDone = false;
        }
    }
};

class RaidEaseWorldScript : public WorldScript
{
public:
    RaidEaseWorldScript() : WorldScript("bot_tactics_raid_ease_world", { WORLDHOOK_ON_AFTER_CONFIG_LOAD }) {}

    void OnAfterConfigLoad(bool /*reload*/) override { LoadRaidEaseConfig(); }
};

void AddSC_bot_tactics_raid_ease()
{
    new RaidEaseUnitScript();
    new RaidEaseSpellScript();
    new RaidEaseMapScript();
    new RaidEaseWorldScript();
}
