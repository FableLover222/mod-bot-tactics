/*
 * mod-bot-tactics - war-bands: small groups of random bots that level together and hunt the enemy in world PvP.
 *
 * Coordinator (WorldScript::OnUpdate, world thread only; nothing is kept as a raw pointer across ticks, every
 * guid is re-resolved with ObjectAccessor::FindPlayer):
 *   - Formation (every SweepMs): per outdoor zone with a real player online, every FormIntervalSec (+-50%) and
 *     with FormChancePct per faction, idle random bots of that zone (ungrouped, no master, not in BG/LFG/queue,
 *     level-matched to a real player there) are put into a group: one leader (keeps grind + new rpg, i.e. it
 *     levels as before), members follow it. One healer and one plate/tank are preferred.
 *   - No-disband workaround (no mod-playerbots change): RandomPlayerbotMgr::ProcessBot(Player*) dissolves
 *     groups led by a random bot. It runs only from the "random bot update" action, which is gated by the
 *     manual value "random bot update" (isUseful + trigger). That value is set to true only by the scheduled
 *     ProcessBot(uint32), and only for ungrouped bots. We reset it to false on every band member every sweep.
 *   - Hunting: a roaming band looks every HuntEvalSec for an enemy real player (or, with BandVsBandPct, an
 *     enemy band) within HuntRadius, commits with HuntChancePct, steers its leader there (rpgInfo GoGrind,
 *     re-issued every 3 s) and, within EngageYards, makes every member attack directly (selection +
 *     "current target" + Attack, like the arena focus code), bypassing the level-hash veto of the pvp strategy.
 *     Arrival (owner 2026-11-16, "members arrive one by one"): the band stops RegroupYards (200) short of the prey,
 *     out of his sight, until every alive member is within 15 yd of the leader (at most RegroupMaxSec); then it
 *     closes in at the pace of its slowest member (the leader waits up to PaceMaxSec while one lags PaceYards).
 *     Stragglers out of combat are teleported to the leader while neither is on a real player's screen
 *     (PullStragglers). Regroup / wait / engage are logged with the band's spread.
 *   - Released members (dissolve, drop, lost) start no fight with a real player or his companions for ReleaseVetoMin
 *     (ReleaseVetoEmpoweredMin for a member raised by notoriety): an ex-member must not hunt him alone.
 *     Optionally the target is PvP-flagged (UpdatePvP(true): the normal 5-minute combat flag) and warned.
 *   - Strength: a band hunts only with MinHuntSize (default BandSize) members alive. Below BandSize, while not
 *     hunting, it recruits idle bots near its leader (GatherRadius, LevelRange of its formation level; a healer
 *     first, never a 3rd one) and gathers again; a straggler is replaced before it is dropped. A band that cannot
 *     get back to MinHuntSize within RecruitTimeoutSec dissolves; a player hunt that drops below MinHuntSize
 *     before engaging is called off without a verdict (the prey gets no cooldown) and the band refills.
 *   - Player-started fights: any damage between a band member and an enemy player or his group's bots (OnDamage,
 *     map threads -> ProcessContacts every second) engages the band's hunt on that player at once (approach,
 *     regroup or empowering hold), or starts an engaged hunt on him for a band that was not hunting him (no
 *     empowerment, no warning). Kill credit: the player died within 10 s of a band member's damage; any other
 *     death (mobs, falling, other players) ends the hunt with no outcome.
 *   - Life: dissolved after LifetimeMin..LifetimeMax minutes, when the leader is gone/changed map, after a
 *     3-minute wipe, below 3 members, or 5 minutes without a real player in its zone.
 *   - Notoriety (escalation): every real player has a tier T (0..MaxTier, table mod_bot_tactics_warband_notoriety,
 *     loaded once, written async). Outcome (owner 2026-11-16): when the band kills its prey it does not decide at
 *     once - it finishes his companions that fought it (contact / combat with a member; alive ones only if within
 *     ParticipateSec, within PreyRadius of a member) for up to SettleSec, then counts: his side killed >=
 *     BandDeadPct of the band -> no change; >= GroupDeadPct of his fighting companions dead (or he was alone, or
 *     nobody fought for him) -> DeathTierLoss (one death costs at most one loss, even with two bands); else (his
 *     companions held) -> no change. Prey alive after an engaged hunt (band wiped / fled / dissolved / timed out):
 *     +1, unless >= SurviveGroupDeadPct of his fighting companions died while the band stayed below BandDeadPct
 *     dead -> no change. The player's message and the log line say which rule applied. A band that commits to a
 *     player with T > 0 is empowered before it arrives (one member per world tick, once per member per band; it
 *     never engages first while an alive member is still queued - the rest is done at once, and members that are
 *     busy (in combat / teleporting) hold the band for at most 10 s):
 *     members below P.level + min(T * LevelPerTier, MaxLevelBonus <= 8) are raised to it - quietly, without
 *     Player::GiveLevel, so neither the bot's own level-up handler (teleport for level) nor the
 *     OnPlayerLevelChanged hooks (level-bracket reset, zone fill relocation) pull it out of the band - and their
 *     gear is re-rolled by PlayerbotFactory::AutoGear with the random-bot ilvl ceiling raised by T * IlvlPerTier.
 *   - Team play (BotTactics.Warband.Team.*), engaged bands, every second: prey group = targets + the prey player's
 *     group within PreyRadius + any enemy player hitting a member.
 *     Focus, KillOrder = healer_first (default): a situational score over the prey (lower = kill first): HP%,
 *     -ExecuteBonus at/below ExecutePct, -HealerBonus for an enemy healer (spec, or HealerObservedHeals recent heal
 *     casts on others, recorded by a UnitScript), +35 while a big defensive is up / -20 per defensive used and still
 *     on cooldown (Ice Block, Divine Shield, Evasion, Cloak, Barkskin, Pain Suppression, Shield Wall, IBF,
 *     Deterrence, ...: sampled every tick), +8 per escape (shaman 0 .. mage / rogue 3, minus spent escapes), +6 per
 *     armor class, +15 tank, -5 per member already on him, +0.3/yd. Not a candidate: immune to the band (Divine
 *     Shield, Ice Block, Cyclone, Deterrence), held in OUR breakable CC, or not reachable (no member within
 *     ReachYards in LoS) - the current focus keeps FocusLostMs of grace for that. Sticky: kept unless the best scores
 *     SwitchMargin better or the focus turns invalid; a focus dropped for immunity / our CC is taken back as soon as
 *     it is valid again. Every change is logged with its reason ("[Warband] #6 focus Pure -> Mia (Pure Polymorph by
 *     us) [...]"). Members immune-blocked on the focus (Hand of Protection vs melee, Cloak vs casters ...) or out of
 *     reach hit their own attacker, else the closest prey they can hurt, never one in our breakable CC.
 *     Off target (OffTargetCc, up to OffTargetCcBots members, bt pvp CC chain at any focus HP): the prey healer while
 *     he is not the focus, else the prey member doing the most damage to the band (double on the band healer).
 *     A healer focus also gets the stun / silence chain at any HP; burst sync (Team.Burst) opens a BurstMs window of
 *     offensive cooldowns ("bt burst") while the focus is locked down or cut off from his team.
 *     KillOrder = legacy: best score (HP% + armor class + a little distance; execute range first; turtled never; the
 *     healer only when low / exposed), kept unless another is SwitchMargin better; the prey healer is controlled by
 *     up to HealerCcBots members.
 *     With 3+ members a prey member hitting the band healer is peeled by one member; rogues / cat druids open from
 *     stealth and the stun chain may open on the focus during OpenerMs; "boost" is kept on.
 *     Switches: bt pvp is forced on for members by Warband.UseBtPvp (per-bot override), independent of
 *     BotTactics.Pvp.Enable; the band chain follows Team.CcChain, not the arena Pvp.Chain/KillWindow/HealerCc.Enable.
 *     Retreat when RetreatDead members are dead (or the healer is dead and the band's average HP is below
 *     RetreatBandPct) while the focus is above RetreatFocusPct, or the
 *     band is below RetreatBandPct while the prey is above RetreatPreyPct. The plan reaches bt pvp on the map
 *     threads through BtTeam (Pvp/BtTeam.h: guid snapshot under a mutex).
 */

#include "BotTactics.h"
#include "Pvp/BtPvp.h"
#include "Pvp/BtTeam.h"

#include "CharacterCache.h"
#include "GameTime.h"
#include "Spell.h"
#include "SpellInfo.h"
#include "Chat.h"
#include "CommandScript.h"
#include "Config.h"
#include "DBCStores.h"
#include "DatabaseEnv.h"
#include "Group.h"
#include "GroupMgr.h"
#include "Guild.h"
#include "Item.h"
#include "Log.h"
#include "Map.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Pet.h"
#include "Player.h"
#include "Random.h"
#include "ScriptMgr.h"
#include "SharedDefines.h"
#include "StringFormat.h"
#include "World.h"

#include "AiFactory.h"
#include "AiObjectContext.h"
#include "PlayerbotAI.h"
#include "PlayerbotAIConfig.h"
#include "PlayerbotFactory.h"
#include "Playerbots.h"
#include "PvpLoadout.h"
#include "RandomPlayerbotMgr.h"
#include "SafeHub.h"
#include "TravelMgr.h"
#include "Value/ArenaCoordValues.h"
#include "PvpUtils.h"
#include "SpellAuras.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <cctype>
#include <cmath>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace Acore::ChatCommands;

namespace
{
    // ------------------------------------------------------------------------------------------------ config
    struct Config
    {
        bool enable = false;
        uint32 sweepMs = 5000;
        uint32 bandSize = 5;
        uint32 minHuntSize = 5;          // members alive needed to start a hunt (MIN_BAND..bandSize)
        uint32 minEngageSize = 4;        // members alive needed to go on with a hunt (MIN_BAND..minHuntSize)
        uint32 recruitTimeoutSec = 180;  // an under-strength band that cannot refill within this dissolves
        // formation mode: hunter = one band per real player, formed for him out of his sight (ping-pong);
        // zone = legacy (bands of both factions form in real players' zones, roam and pick their prey)
        bool hunterFormation = true;
        bool alliedBands = false;        // zone mode: also form bands of the real player's own faction
        uint32 maxHuntBandsPerPlayer = 1;
        float gatherMinYards = 250.0f;   // hunter band gathering point: this far from the prey ...
        float gatherMaxYards = 450.0f;   // ... up to this far
        float hideMinYards = 150.0f;     // a spot out of the prey's LoS counts as hidden from this distance on
        float pullYards = 1500.0f;       // recruits: idle bots within this of the prey (out of his sight)
        bool lockMembers = true;         // members: no group / rpg / quest / grind strategies, stray mob aggro dropped
        float recallYards = 150.0f;      // a member this far from its leader is teleported back when nobody sees it
        // arrival (owner 2026-11-16: "members arrive one by one"): the band stops RegroupYards short of the prey,
        // pulls its stragglers to the leader while nobody sees them, and closes in at the pace of its slowest member
        float regroupYards = 200.0f;     // regroup point: this far from the prey (beyond HideMinYards: out of sight)
        uint32 regroupMaxMs = 30000;     // longest regroup hold
        float paceYards = 25.0f;         // closing in: the leader waits while an alive member is this far behind
        uint32 paceMaxMs = 6000;         // ... at most this long per wait
        bool pullStragglers = true;      // regroup / pace: teleport a straggler to the leader when both are hidden
        // released members (dissolve / drop / lost): no fight started on a real player or his companions for this
        // long (live 2026-11-16: an ex-member left empowered at 79 jumped the 74 player alone, then fled)
        uint32 releaseVetoMin = 20;
        uint32 releaseVetoEmpoweredMin = 120;  // ... members that were raised / re-geared by notoriety
        bool composition = true;         // role composition by the prey's notoriety tier
        uint32 doubleHealerPct = 50;     // tier 8: chance of a 2-healer band
        // after the hunt (hunter bands): roam elsewhere in the zone (ambient world PvP vs enemy bots) or dissolve
        uint32 roamPct = 50;
        uint32 roamMinMin = 5;
        uint32 roamMaxMin = 15;
        float roamYards = 700.0f;        // roam spot: at least this far from every real player
        bool roamAmbientPvp = true;
        uint32 minLevel = 10;
        uint32 levelRange = 3;
        float gatherRadius = 200.0f;
        float gatherTeleportYards = 0.0f;
        uint32 formIntervalSec = 120;
        uint32 formChancePct = 50;
        uint32 maxBots = 200;
        uint32 maxBandsPerZone = 2;
        uint32 lifetimeMin = 20;
        uint32 lifetimeMax = 60;
        float huntRadius = 300.0f;
        uint32 huntEvalSec = 20;
        uint32 huntChancePct = 35;
        uint32 bandVsBandPct = 0;
        uint32 maxLevelGap = 3;
        uint32 maxLevelGapBelow = 5;
        uint32 targetCooldownMin = 20;
        uint32 bandRestMin = 5;
        uint32 huntTimeoutSec = 180;
        float engageYards = 40.0f;
        bool flagTarget = true;
        bool warnTarget = true;
        bool useBtPvp = true;
        std::unordered_set<uint32> zoneBlacklist;
        bool debug = false;
        std::string eventFile;  // JSON lines for BotChat (engage / outcome of player hunts); "" = off
        // notoriety
        bool notoEnable = true;
        uint32 notoMaxTier = 8;
        uint32 levelPerTier = 1;
        uint32 maxLevelBonus = 8;  // hard cap 8 (owner rule: never more than 8 levels above the player)
        uint32 ilvlPerTier = 5;
        uint32 maxItemLevel = 0;  // empower gear ceiling never above this (0 = off; progression phase cap)
        uint32 maxBandLevel = 79; // owner 2026-11-13: empower never raises a band above this (unless the prey is higher);
                                  // the levels it would have added become extra gear ceiling instead
        uint32 deathTierLoss = 1;
        // outcome of a fight with a grouped prey (owner 2026-11-16: "my whole team was killed and I kept my tier")
        uint32 settleMs = 30000;          // after the prey's death the band finishes his fighting companions this long
        uint32 participateMs = 10000;     // an alive companion counts only if he fought the band this recently
        uint32 groupDeadPct = 50;         // prey dead + at least this % of his fighting companions dead -> tier loss
        uint32 bandDeadPct = 50;          // ... unless his side killed at least this % of the band (no change)
        uint32 surviveGroupDeadPct = 51;  // prey alive, this % of companions dead, band below BandDeadPct: no change
        // safe hub (BotTactics.SafeHub.*; also drives playerbots' world-PvP target picks through ai::pvp::safehub)
        bool safeHubEnable = true;
        float safeHubRadius = 70.0f;
        uint32 safeHubCacheMs = 6000;
        uint32 safeHubGraceMs = 3000;
        uint32 safeHubDefendMs = 10000;
        bool dissolveOnOutcome = true;  // BotTactics.Warband.DissolveOnOutcome
        // team play of an engaged band (BotTactics.Warband.Team.*)
        struct Team
        {
            bool enable = true;
            bool healerFirst = true;       // KillOrder: healer_first (situational score) | legacy (HP + armor)
            uint32 focusEvalMs = 1000;
            float executePct = 30.0f;
            float reachYards = 45.0f;      // healer_first: "reachable" = a member within this and in LoS
            uint32 focusLostMs = 4000;     // ... a focus (or the healer bonus) unreachable this long is dropped
            float healerBonus = 60.0f;     // score bonus of a reachable, valid enemy healer (spec or observed)
            float executeBonus = 150.0f;   // score bonus of an enemy at/below ExecutePct
            float healerObservedHeals = 3.0f;  // decayed heal casts on others that mark a non-healer spec as healer
            bool offTargetCc = true;       // healer_first: spare CC on the most dangerous other enemy
            uint32 offTargetCcBots = 2;
            bool ccChain = true;           // band CC chain (own switch; not BotTactics.Pvp.Enable / Pvp.Chain.Enable)
            bool burst = true;             // burst sync on a locked-down / isolated focus
            uint32 burstMs = 4000;
            float healerFocusPct = 40.0f;  // the prey healer becomes the focus only at/below this (or when exposed)
            float switchMargin = 15.0f;    // hysteresis: a new focus must score this much better
            float preyRadius = 50.0f;      // prey group = target + his group members within this of him
            bool healerCc = true;
            uint32 healerCcBots = 2;
            float healerCcPct = 80.0f;
            bool peel = true;
            bool opener = true;
            uint32 openerMs = 6000;
            bool boost = true;
            bool retreat = true;
            uint32 retreatDead = 2;
            float retreatFocusPct = 50.0f;
            float retreatBandPct = 30.0f;
            float retreatPreyPct = 60.0f;
            float retreatYards = 80.0f;
            uint32 retreatMinFightMs = 5000;
        } team;
    };

    Config cfg;
    bool g_enabled = false;  // live switch (.warband on|off), initialised from cfg.enable
    bool g_loaded = false;

    constexpr uint32 FAST_TICK_MS = 1000;
    constexpr uint32 STEER_MS = 3000;
    constexpr float TOGETHER_YARDS = 15.0f;    // regroup: every alive member this close to the leader
    constexpr uint64 WIPE_DISSOLVE_MS = 3 * MINUTE * IN_MILLISECONDS;
    constexpr uint64 LEADER_DEAD_DISSOLVE_MS = 5 * MINUTE * IN_MILLISECONDS;
    constexpr uint64 NO_PLAYER_DISSOLVE_MS = 5 * MINUTE * IN_MILLISECONDS;
    constexpr uint64 RECENT_DEATH_MS = 10 * MINUTE * IN_MILLISECONDS;
    constexpr uint64 GATHER_MAX_MS = 90 * IN_MILLISECONDS;
    constexpr float RESTEER_YARDS = 150.0f;
    constexpr float DROP_YARDS = 400.0f;
    constexpr uint32 MIN_BAND = 3;
    constexpr uint64 EMPOWER_HOLD_MAX_MS = 10 * IN_MILLISECONDS;  // longest a hunt waits for busy members
    constexpr uint64 EMPOWER_HOLD_GAVE_UP = ~uint64(0);

    std::unordered_set<uint32> ParseIdList(std::string const& csv)
    {
        std::unordered_set<uint32> out;
        std::string cur;
        auto flush = [&]()
        {
            if (!cur.empty())
            {
                uint32 v = uint32(std::strtoul(cur.c_str(), nullptr, 10));
                if (v)
                    out.insert(v);
            }
            cur.clear();
        };
        for (char c : csv)
        {
            if (c >= '0' && c <= '9')
                cur.push_back(c);
            else
                flush();
        }
        flush();
        return out;
    }

    void LoadConfig()
    {
        Config c;
        c.enable = sConfigMgr->GetOption<bool>("BotTactics.Warband.Enable", false);
        c.sweepMs = std::max<uint32>(1000, sConfigMgr->GetOption<uint32>("BotTactics.Warband.SweepMs", 5000));
        c.bandSize = std::clamp<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.Warband.BandSize", 5), MIN_BAND, 5);
        c.minHuntSize = std::clamp<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.Warband.MinHuntSize", c.bandSize),
                                           MIN_BAND, c.bandSize);
        c.minEngageSize = std::clamp<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.Warband.MinEngageSize", 4),
                                             MIN_BAND, c.minHuntSize);
        c.recruitTimeoutSec =
            std::max<uint32>(10, sConfigMgr->GetOption<uint32>("BotTactics.Warband.RecruitTimeoutSec", 180));
        {
            std::string fm = sConfigMgr->GetOption<std::string>("BotTactics.Warband.Formation", "hunter");
            std::transform(fm.begin(), fm.end(), fm.begin(), [](unsigned char ch) { return char(std::tolower(ch)); });
            c.hunterFormation = fm != "zone";
            if (fm != "zone" && fm != "hunter")
                LOG_ERROR("module", "[Warband] BotTactics.Warband.Formation = '{}' unknown, using hunter", fm);
        }
        c.alliedBands = sConfigMgr->GetOption<bool>("BotTactics.Warband.AlliedBands", false);
        c.maxHuntBandsPerPlayer =
            std::max<uint32>(1, sConfigMgr->GetOption<uint32>("BotTactics.Warband.MaxHuntBandsPerPlayer", 1));
        c.gatherMinYards = std::max(50.0f, sConfigMgr->GetOption<float>("BotTactics.Warband.GatherMinYards", 250.0f));
        c.gatherMaxYards =
            std::max(c.gatherMinYards + 20.0f, sConfigMgr->GetOption<float>("BotTactics.Warband.GatherMaxYards", 450.0f));
        c.hideMinYards = sConfigMgr->GetOption<float>("BotTactics.Warband.HideMinYards", 150.0f);
        c.pullYards = std::max(200.0f, sConfigMgr->GetOption<float>("BotTactics.Warband.PullYards", 1500.0f));
        c.lockMembers = sConfigMgr->GetOption<bool>("BotTactics.Warband.LockMembers", true);
        c.recallYards = std::max(40.0f, sConfigMgr->GetOption<float>("BotTactics.Warband.RecallYards", 150.0f));
        c.regroupYards = std::clamp(sConfigMgr->GetOption<float>("BotTactics.Warband.RegroupYards", 200.0f), 60.0f, 400.0f);
        c.regroupMaxMs =
            std::clamp<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.Warband.RegroupMaxSec", 30), 5, 120) * IN_MILLISECONDS;
        c.paceYards = std::max(10.0f, sConfigMgr->GetOption<float>("BotTactics.Warband.PaceYards", 25.0f));
        c.paceMaxMs = std::min<uint32>(30, sConfigMgr->GetOption<uint32>("BotTactics.Warband.PaceMaxSec", 6)) * IN_MILLISECONDS;
        c.pullStragglers = sConfigMgr->GetOption<bool>("BotTactics.Warband.PullStragglers", true);
        c.releaseVetoMin = sConfigMgr->GetOption<uint32>("BotTactics.Warband.ReleaseVetoMin", 20);
        c.releaseVetoEmpoweredMin = sConfigMgr->GetOption<uint32>("BotTactics.Warband.ReleaseVetoEmpoweredMin", 120);
        c.composition = sConfigMgr->GetOption<bool>("BotTactics.Warband.Composition.Enable", true);
        c.doubleHealerPct =
            std::min<uint32>(100, sConfigMgr->GetOption<uint32>("BotTactics.Warband.Composition.DoubleHealerPct", 50));
        c.roamPct = std::min<uint32>(100, sConfigMgr->GetOption<uint32>("BotTactics.Warband.AfterHunt.RoamPct", 50));
        c.roamMinMin = std::max<uint32>(1, sConfigMgr->GetOption<uint32>("BotTactics.Warband.AfterHunt.RoamMinMinutes", 5));
        c.roamMaxMin =
            std::max(c.roamMinMin, sConfigMgr->GetOption<uint32>("BotTactics.Warband.AfterHunt.RoamMaxMinutes", 15));
        c.roamYards = std::max(300.0f, sConfigMgr->GetOption<float>("BotTactics.Warband.AfterHunt.RoamYards", 700.0f));
        c.roamAmbientPvp = sConfigMgr->GetOption<bool>("BotTactics.Warband.AfterHunt.AmbientPvp", true);
        c.minLevel = sConfigMgr->GetOption<uint32>("BotTactics.Warband.MinLevel", 10);
        c.levelRange = sConfigMgr->GetOption<uint32>("BotTactics.Warband.LevelRange", 3);
        c.gatherRadius = sConfigMgr->GetOption<float>("BotTactics.Warband.GatherRadius", 200.0f);
        c.gatherTeleportYards = sConfigMgr->GetOption<float>("BotTactics.Warband.GatherTeleportYards", 0.0f);
        c.formIntervalSec = std::max<uint32>(10, sConfigMgr->GetOption<uint32>("BotTactics.Warband.FormIntervalSec", 120));
        c.formChancePct = std::min<uint32>(100, sConfigMgr->GetOption<uint32>("BotTactics.Warband.FormChancePct", 50));
        c.maxBots = sConfigMgr->GetOption<uint32>("BotTactics.Warband.MaxBots", 200);
        c.maxBandsPerZone = sConfigMgr->GetOption<uint32>("BotTactics.Warband.MaxBandsPerZone", 2);
        c.lifetimeMin = std::max<uint32>(1, sConfigMgr->GetOption<uint32>("BotTactics.Warband.LifetimeMin", 20));
        c.lifetimeMax = std::max(c.lifetimeMin, sConfigMgr->GetOption<uint32>("BotTactics.Warband.LifetimeMax", 60));
        c.huntRadius = sConfigMgr->GetOption<float>("BotTactics.Warband.HuntRadius", 300.0f);
        c.huntEvalSec = std::max<uint32>(1, sConfigMgr->GetOption<uint32>("BotTactics.Warband.HuntEvalSec", 20));
        c.huntChancePct = std::min<uint32>(100, sConfigMgr->GetOption<uint32>("BotTactics.Warband.HuntChancePct", 35));
        c.bandVsBandPct = std::min<uint32>(100, sConfigMgr->GetOption<uint32>("BotTactics.Warband.BandVsBandPct", 0));
        c.maxLevelGap = sConfigMgr->GetOption<uint32>("BotTactics.Warband.MaxLevelGap", 3);
        c.maxLevelGapBelow = sConfigMgr->GetOption<uint32>("BotTactics.Warband.MaxLevelGapBelow", 5);
        c.targetCooldownMin = sConfigMgr->GetOption<uint32>("BotTactics.Warband.TargetCooldownMin", 20);
        c.bandRestMin = sConfigMgr->GetOption<uint32>("BotTactics.Warband.BandRestMin", 5);
        c.huntTimeoutSec = std::max<uint32>(10, sConfigMgr->GetOption<uint32>("BotTactics.Warband.HuntTimeoutSec", 180));
        c.engageYards = sConfigMgr->GetOption<float>("BotTactics.Warband.EngageYards", 40.0f);
        c.flagTarget = sConfigMgr->GetOption<bool>("BotTactics.Warband.FlagTarget", true);
        c.warnTarget = sConfigMgr->GetOption<bool>("BotTactics.Warband.WarnTarget", true);
        c.useBtPvp = sConfigMgr->GetOption<bool>("BotTactics.Warband.UseBtPvp", true);
        c.zoneBlacklist = ParseIdList(sConfigMgr->GetOption<std::string>("BotTactics.Warband.ZoneBlacklist", ""));
        c.debug = sConfigMgr->GetOption<bool>("BotTactics.Debug", false);
        c.eventFile = sConfigMgr->GetOption<std::string>("BotTactics.Warband.EventFile", "");
        c.notoEnable = sConfigMgr->GetOption<bool>("BotTactics.Warband.Notoriety.Enable", true);
        c.notoMaxTier = std::min<uint32>(100, sConfigMgr->GetOption<uint32>("BotTactics.Warband.Notoriety.MaxTier", 8));
        c.levelPerTier = sConfigMgr->GetOption<uint32>("BotTactics.Warband.Notoriety.LevelPerTier", 1);
        c.maxLevelBonus = std::min<uint32>(8, sConfigMgr->GetOption<uint32>("BotTactics.Warband.Notoriety.MaxLevelBonus", 8));
        c.ilvlPerTier = sConfigMgr->GetOption<uint32>("BotTactics.Warband.Notoriety.IlvlPerTier", 5);
        c.maxItemLevel = sConfigMgr->GetOption<uint32>("BotTactics.Warband.MaxItemLevel", 0);
        c.maxBandLevel = sConfigMgr->GetOption<uint32>("BotTactics.Warband.Notoriety.MaxBandLevel", 79);
        c.deathTierLoss = sConfigMgr->GetOption<uint32>("BotTactics.Warband.Notoriety.DeathTierLoss", 1);
        c.settleMs =
            std::min<uint32>(120, sConfigMgr->GetOption<uint32>("BotTactics.Warband.Notoriety.SettleSec", 30)) *
            IN_MILLISECONDS;
        c.participateMs = std::clamp<uint32>(
                              sConfigMgr->GetOption<uint32>("BotTactics.Warband.Notoriety.ParticipateSec", 10), 2, 60) *
                          IN_MILLISECONDS;
        c.groupDeadPct =
            std::clamp<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.Warband.Notoriety.GroupDeadPct", 50), 1, 100);
        c.bandDeadPct =
            std::clamp<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.Warband.Notoriety.BandDeadPct", 50), 1, 101);
        c.surviveGroupDeadPct = std::clamp<uint32>(
            sConfigMgr->GetOption<uint32>("BotTactics.Warband.Notoriety.SurviveGroupDeadPct", 51), 1, 101);
        c.safeHubEnable = sConfigMgr->GetOption<bool>("BotTactics.SafeHub.Enable", true);
        c.safeHubRadius = std::clamp(sConfigMgr->GetOption<float>("BotTactics.SafeHub.Radius", 70.0f), 10.0f, 150.0f);
        c.safeHubCacheMs =
            std::clamp<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.SafeHub.CacheSec", 6), 1, 30) * IN_MILLISECONDS;
        c.safeHubGraceMs = sConfigMgr->GetOption<uint32>("BotTactics.SafeHub.GraceMs", 3000);
        c.safeHubDefendMs = sConfigMgr->GetOption<uint32>("BotTactics.SafeHub.DefendSec", 10) * IN_MILLISECONDS;
        ai::pvp::safehub::Configure(c.safeHubEnable, c.safeHubRadius, c.safeHubCacheMs);
        c.dissolveOnOutcome = sConfigMgr->GetOption<bool>("BotTactics.Warband.DissolveOnOutcome", true);
        {
            auto& t = c.team;
            std::string const p = "BotTactics.Warband.Team.";
            t.enable = sConfigMgr->GetOption<bool>(p + "Enable", true);
            {
                std::string ko = sConfigMgr->GetOption<std::string>(p + "KillOrder", "healer_first");
                std::transform(ko.begin(), ko.end(), ko.begin(), [](unsigned char ch) { return char(std::tolower(ch)); });
                t.healerFirst = ko != "legacy";
                if (ko != "legacy" && ko != "healer_first")
                    LOG_ERROR("module", "[Warband] BotTactics.Warband.Team.KillOrder = '{}' unknown, using healer_first", ko);
            }
            t.focusEvalMs = std::max<uint32>(250, sConfigMgr->GetOption<uint32>(p + "FocusEvalMs", 1000));
            t.executePct = sConfigMgr->GetOption<float>(p + "ExecutePct", 30.0f);
            t.reachYards = sConfigMgr->GetOption<float>(p + "ReachYards", 45.0f);
            t.focusLostMs = sConfigMgr->GetOption<uint32>(p + "FocusLostMs", 4000);
            t.healerBonus = sConfigMgr->GetOption<float>(p + "HealerBonus", 60.0f);
            t.executeBonus = sConfigMgr->GetOption<float>(p + "ExecuteBonus", 150.0f);
            t.healerObservedHeals = sConfigMgr->GetOption<float>(p + "HealerObservedHeals", 3.0f);
            t.offTargetCc = sConfigMgr->GetOption<bool>(p + "OffTargetCc", true);
            t.offTargetCcBots = std::min<uint32>(5, sConfigMgr->GetOption<uint32>(p + "OffTargetCcBots", 2));
            t.ccChain = sConfigMgr->GetOption<bool>(p + "CcChain", true);
            t.burst = sConfigMgr->GetOption<bool>(p + "Burst", true);
            t.burstMs = sConfigMgr->GetOption<uint32>(p + "BurstMs", 4000);
            t.healerFocusPct = sConfigMgr->GetOption<float>(p + "HealerFocusPct", 40.0f);
            t.switchMargin = sConfigMgr->GetOption<float>(p + "SwitchMargin", 15.0f);
            t.preyRadius = sConfigMgr->GetOption<float>(p + "PreyRadius", 50.0f);
            t.healerCc = sConfigMgr->GetOption<bool>(p + "HealerCc", true);
            t.healerCcBots = std::min<uint32>(5, sConfigMgr->GetOption<uint32>(p + "HealerCcBots", 2));
            t.healerCcPct = sConfigMgr->GetOption<float>(p + "HealerCcPct", 80.0f);
            t.peel = sConfigMgr->GetOption<bool>(p + "Peel", true);
            t.opener = sConfigMgr->GetOption<bool>(p + "Opener", true);
            t.openerMs = sConfigMgr->GetOption<uint32>(p + "OpenerMs", 6000);
            t.boost = sConfigMgr->GetOption<bool>(p + "Boost", true);
            t.retreat = sConfigMgr->GetOption<bool>(p + "Retreat", true);
            t.retreatDead = std::max<uint32>(1, sConfigMgr->GetOption<uint32>(p + "RetreatDead", 2));
            t.retreatFocusPct = sConfigMgr->GetOption<float>(p + "RetreatFocusPct", 50.0f);
            t.retreatBandPct = sConfigMgr->GetOption<float>(p + "RetreatBandPct", 30.0f);
            t.retreatPreyPct = sConfigMgr->GetOption<float>(p + "RetreatPreyPct", 60.0f);
            t.retreatYards = sConfigMgr->GetOption<float>(p + "RetreatYards", 80.0f);
            t.retreatMinFightMs = sConfigMgr->GetOption<uint32>(p + "RetreatMinFightMs", 5000);
        }
        cfg = std::move(c);
        if (!g_loaded)
            g_enabled = cfg.enable;
        g_loaded = true;
        LOG_INFO("module",
                 "[Warband] config: enable={} size={} minHunt={} recruitTimeout={}s levelRange={} formEvery={}s "
                 "chance={}% maxBots={} maxBandsPerZone={} life={}-{}min huntRadius={} huntChance={}% bandVsBand={}% "
                 "flagTarget={}",
                 cfg.enable, cfg.bandSize, cfg.minHuntSize, cfg.recruitTimeoutSec, cfg.levelRange, cfg.formIntervalSec, cfg.formChancePct, cfg.maxBots,
                 cfg.maxBandsPerZone, cfg.lifetimeMin, cfg.lifetimeMax, cfg.huntRadius, cfg.huntChancePct,
                 cfg.bandVsBandPct, cfg.flagTarget);
        LOG_INFO("module",
                 "[Warband] formation: {} (allied bands {}, {} hunting band(s) per player, gather {:.0f}-{:.0f} yd, hide "
                 ">= {:.0f} yd, pull {:.0f} yd) minEngage={} lockMembers={} (recall {:.0f} yd) composition={} (2 healers "
                 "at tier 8: {}%) after hunt: roam {}% for {}-{} min >= {:.0f} yd from players (ambient pvp {})",
                 cfg.hunterFormation ? "hunter" : "zone", cfg.alliedBands, cfg.maxHuntBandsPerPlayer, cfg.gatherMinYards,
                 cfg.gatherMaxYards, cfg.hideMinYards, cfg.pullYards, cfg.minEngageSize, cfg.lockMembers, cfg.recallYards,
                 cfg.composition, cfg.doubleHealerPct, cfg.roamPct, cfg.roamMinMin, cfg.roamMaxMin, cfg.roamYards,
                 cfg.roamAmbientPvp);
        LOG_INFO("module",
                 "[Warband] arrival: regroup {:.0f} yd from the prey (hold <= {}s, together {:.0f} yd), pace {:.0f} yd "
                 "(wait <= {}s), pull stragglers out of sight {}; released members leave real players alone {} min "
                 "(empowered {} min)",
                 cfg.regroupYards, cfg.regroupMaxMs / IN_MILLISECONDS, TOGETHER_YARDS, cfg.paceYards,
                 cfg.paceMaxMs / IN_MILLISECONDS, cfg.pullStragglers, cfg.releaseVetoMin, cfg.releaseVetoEmpoweredMin);
        LOG_INFO("module", "[Warband] safe hub: enable={} radius={} yd cache={}ms grace={}ms defend={}ms",
                 cfg.safeHubEnable, cfg.safeHubRadius, cfg.safeHubCacheMs, cfg.safeHubGraceMs, cfg.safeHubDefendMs);
        LOG_INFO("module",
                 "[Warband] notoriety config: enable={} maxTier={} levelPerTier={} maxLevelBonus={} ilvlPerTier={} "
                 "maxItemLevel={} deathTierLoss={} settle={}s participate={}s groupDead={}% bandDead={}% "
                 "surviveGroupDead={}%",
                 cfg.notoEnable, cfg.notoMaxTier, cfg.levelPerTier, cfg.maxLevelBonus, cfg.ilvlPerTier,
                 cfg.maxItemLevel ? std::to_string(cfg.maxItemLevel) : "off", cfg.deathTierLoss,
                 cfg.settleMs / IN_MILLISECONDS, cfg.participateMs / IN_MILLISECONDS, cfg.groupDeadPct,
                 cfg.bandDeadPct, cfg.surviveGroupDeadPct);
        LOG_INFO("module", "[Warband] event file: {}", cfg.eventFile.empty() ? "off" : cfg.eventFile);
        LOG_INFO("module",
                 "[Warband] team config: enable={} focusEval={}ms execute={}% healerFocus={}% margin={} healerCc={} "
                 "(bots {}, focus<={}%) peel={} opener={}({}ms) boost={} retreat={} (dead {}, focus>{}%, band<{}% vs "
                 "prey>{}%, {} yd)",
                 cfg.team.enable, cfg.team.focusEvalMs, cfg.team.executePct, cfg.team.healerFocusPct,
                 cfg.team.switchMargin, cfg.team.healerCc, cfg.team.healerCcBots, cfg.team.healerCcPct, cfg.team.peel,
                 cfg.team.opener, cfg.team.openerMs, cfg.team.boost, cfg.team.retreat, cfg.team.retreatDead,
                 cfg.team.retreatFocusPct, cfg.team.retreatBandPct, cfg.team.retreatPreyPct, cfg.team.retreatYards);
        LOG_INFO("module",
                 "[Warband] team kill order: {} (reach {} yd, lost {}ms, healer bonus {}, execute bonus {}, observed heals {}) "
                 "offTargetCc={} (bots {}) ccChain={} (useBtPvp={}) burst={} ({}ms)",
                 cfg.team.healerFirst ? "healer_first" : "legacy", cfg.team.reachYards, cfg.team.focusLostMs,
                 cfg.team.healerBonus, cfg.team.executeBonus, cfg.team.healerObservedHeals, cfg.team.offTargetCc,
                 cfg.team.offTargetCcBots, cfg.team.ccChain, cfg.useBtPvp, cfg.team.burst, cfg.team.burstMs);
    }

    // ------------------------------------------------------------------------------------------------ state
    enum class BandState : uint8
    {
        Gathering,
        Roaming,
        Hunting,
        Resting
    };

    char const* StateName(BandState s)
    {
        switch (s)
        {
            case BandState::Gathering: return "gathering";
            case BandState::Roaming: return "roaming";
            case BandState::Hunting: return "hunting";
            case BandState::Resting: return "resting";
        }
        return "?";
    }

    struct Band
    {
        uint32 id = 0;
        TeamId team = TEAM_NEUTRAL;
        uint32 mapId = 0;
        uint32 zoneId = 0;
        ObjectGuid leader;
        std::vector<ObjectGuid> members;  // includes the leader
        std::set<ObjectGuid> overridden;  // bt pvp overrides we set (undone on release)
        BandState state = BandState::Gathering;
        uint64 bornMs = 0;
        uint8 baseLevel = 0;       // leader level at formation: recruits are taken within LevelRange of it
        uint64 gatherStartMs = 0;  // Gathering since (formation or the last recruit)
        uint64 shortSinceMs = 0;   // below MinHuntSize since (0 = at strength)
        uint64 empowerHoldMs = 0;  // hunt held for pending empowerment since (0 = not holding)
        uint64 dieAtMs = 0;
        uint64 nextEvalMs = 0;
        uint64 restUntilMs = 0;
        // hunt
        ObjectGuid targetPlayer;
        uint32 targetBand = 0;
        bool forced = false;
        bool engaged = false;
        uint64 huntStartMs = 0;
        uint64 regroupStartMs = 0;
        bool regrouped = false;
        uint64 paceSinceMs = 0;    // closing in: leader waiting for a straggler since (0 = moving)
        uint32 pulledTotal = 0;    // stragglers teleported to the leader during this hunt's approach
        uint64 lastSteerMs = 0;
        uint64 lastFlagMs = 0;
        // notoriety: members already empowered (at most once per member per band)
        std::set<ObjectGuid> empowered;
        // team play (engaged): focus with hysteresis, prey healer control, peel, opener, retreat
        ObjectGuid focus;
        uint64 nextFocusEvalMs = 0;
        uint64 engagedAtMs = 0;
        bool openerDone = false;
        uint64 openerUntilGameMs = 0;
        ObjectGuid ccTarget;  // off target the ccBots control (legacy: the prey healer)
        std::vector<ObjectGuid> ccBots;
        std::unordered_map<uint64, uint64> reachableAtMs;  // prey raw guid -> last g_now it was reachable
        ObjectGuid returnTo;          // focus dropped for a temporary reason (immune / our CC): back on it when valid
        uint64 returnUntilMs = 0;
        uint64 burstUntilGameMs = 0;
        ObjectGuid peeler;
        ObjectGuid peelTarget;
        uint64 retreatUntilMs = 0;
        // safe hub: prey in a town / rest area -> hold (after the grace if engaged) until he leaves it
        uint64 hubSinceMs = 0;
        bool hubHeld = false;
        uint64 preyStruckMs = 0;  // last time the prey hit us while we were not attacking him
        // outcome: set when an engaged player hunt is decided (defeat / win); FastTick dissolves the band
        std::string finish;
        // outcome of a player hunt: when the prey died to the band (0 = alive; then the band settles the fight with
        // his companions for up to SettleSec), and the prey's companions that fought the band (raw guid -> last
        // contact / combat with a member, g_now)
        uint64 preyDeadAtMs = 0;
        std::unordered_map<uint64, uint64> preyParts;
        // event file (BotChat): engage line written once per hunt; focus names seen during the fight
        bool engageEventSent = false;
        std::string firstFocusName;
        std::vector<std::string> focusNames;
        // health
        uint64 wipedSinceMs = 0;
        uint64 leaderDeadSinceMs = 0;
        uint64 noPlayerSinceMs = 0;
        // hunter formation: the real player this band was formed for, his tier at formation, gathering point
        ObjectGuid forPlayer;
        uint32 tier = 0;
        bool hasGather = false;
        float gx = 0.0f, gy = 0.0f, gz = 0.0f;
        // after the hunt: afterHunt = FastTick decides (roam or dissolve); postHunt = roaming elsewhere until roamUntilMs
        bool afterHunt = false;
        bool postHunt = false;
        bool relocating = false;  // postHunt: still walking out of the players' sight
        float rx = 0.0f, ry = 0.0f, rz = 0.0f;
        uint64 roamUntilMs = 0;
        uint64 relocateSinceMs = 0;
        std::string afterWhy;
    };

    struct RealPlayerInfo
    {
        ObjectGuid guid;
        uint32 mapId;
        uint32 zoneId;
        TeamId team;
        uint8 level;
    };

    std::map<uint32, Band> g_bands;  // id -> band
    uint32 g_nextBandId = 1;
    uint64 g_now = 0;
    std::unordered_map<uint64, uint64> g_zoneNextForm;      // (map << 32 | zone) -> due time
    std::unordered_map<uint64, uint64> g_playerNextForm;    // hunter formation: player raw guid -> due time
    std::unordered_map<uint64, uint64> g_playerCooldown;    // player raw guid -> no hunt before
    std::unordered_map<uint64, uint64> g_playerDiedToBand;  // player raw guid -> time of death
    std::unordered_map<uint64, uint64> g_deathTierTaken;    // player raw guid -> time of the death that cost a tier
    std::unordered_set<uint64> g_memberSet;                 // raw guids of all band members
    std::mutex g_activeLock;                                 // guards g_activeSet (read from map threads)
    std::unordered_set<uint64> g_activeSet;
    // War-band members are always active (else bands far from real players crawl and every hunt times out).
    bool ForceActiveHook(Player* bot)
    {
        if (!bot)
            return false;
        if (BotTactics::DuelBenchFighter(bot))
            return true;  // bench fighters: always active, no world-PvP odds roll (v101 world-fight idles)
        std::lock_guard<std::mutex> lock(g_activeLock);
        return g_activeSet.count(bot->GetGUID().GetRawValue()) != 0;
    }

    // PvP contact between band members and players outside the band (any band state: approaching, gathering,
    // empowering hold, roaming), recorded on map threads by UnitScript::OnDamage (RecordPvpContact) and drained by
    // the coordinator every FastTick (ProcessContacts). A contact makes a hunt ENGAGED (or starts an engaged hunt
    // on the player behind it); the last damage a band member did to each player decides kill credit.
    struct PvpContact
    {
        uint64 member;  // band member raw guid
        uint64 other;   // the other player (real player or one of his group's bots)
        bool memberHit; // true: the member dealt the damage
    };
    struct BandHit
    {
        uint64 member = 0;
        uint64 atMs = 0;  // GameTime ms
    };
    constexpr uint64 CONTACT_THROTTLE_MS = 1000;  // one queued contact per (member, other, direction) per second
    constexpr uint64 KILL_CREDIT_MS = 10000;      // a death counts for the band if a member hit him within this
    std::atomic<bool> g_contactWanted{false};
    std::mutex g_contactLock;  // guards the three below (map threads write, world thread drains)
    std::vector<PvpContact> g_contacts;
    std::map<std::tuple<uint64, uint64, bool>, uint64> g_contactSeen;
    std::unordered_map<uint64, BandHit> g_lastBandHit;  // player raw -> last damage by any band member

    uint64 ContactNowMs() { return uint64(GameTime::GetGameTimeMS().count()); }

    // Map threads.
    void RecordPvpContact(Unit* attacker, Unit* victim)
    {
        if (!g_contactWanted.load(std::memory_order_relaxed) || !attacker || !victim ||
            victim->GetTypeId() != TYPEID_PLAYER)
            return;
        Player* a = attacker->GetCharmerOrOwnerPlayerOrPlayerItself();
        Player* v = victim->ToPlayer();
        if (!a || !v || a == v || a->GetTeamId() == v->GetTeamId())
            return;
        uint64 const ar = a->GetGUID().GetRawValue(), vr = v->GetGUID().GetRawValue();
        bool aIn, vIn;
        {
            std::lock_guard<std::mutex> lock(g_activeLock);
            aIn = g_activeSet.count(ar) != 0;
            vIn = g_activeSet.count(vr) != 0;
        }
        if (aIn == vIn)  // no band involved, or band vs band (CommitBand handles those)
            return;
        uint64 const now = ContactNowMs();
        uint64 const member = aIn ? ar : vr, other = aIn ? vr : ar;
        std::lock_guard<std::mutex> lock(g_contactLock);
        if (aIn)
            g_lastBandHit[vr] = {ar, now};
        uint64& seen = g_contactSeen[std::make_tuple(member, other, aIn)];
        if (seen && now - seen < CONTACT_THROTTLE_MS)
            return;
        seen = now;
        g_contacts.push_back({member, other, aIn});
    }

    // World thread: did a member of `members` damage `victim` within KILL_CREDIT_MS?
    bool BandHitRecently(std::vector<ObjectGuid> const& members, ObjectGuid victim)
    {
        std::lock_guard<std::mutex> lock(g_contactLock);
        auto it = g_lastBandHit.find(victim.GetRawValue());
        if (it == g_lastBandHit.end() || ContactNowMs() - it->second.atMs > KILL_CREDIT_MS)
            return false;
        uint64 const m = it->second.member;
        return std::any_of(members.begin(), members.end(), [m](ObjectGuid const& g) { return g.GetRawValue() == m; });
    }
    // Members of a band whose engaged hunt ended (defeat or win) must not pick that player again on their own
    // (playerbots world PvP, through ai::pvp::safehub::SetTargetVeto) for TargetCooldownMin. Read on map threads.
    std::mutex g_vetoLock;
    std::unordered_map<uint64, std::pair<uint64, uint64>> g_veto;  // bot raw guid -> (player raw guid, until game ms)
    std::unordered_set<uint64> g_ambientSet;  // members of bands roaming after their hunt: bots only, no real player
    std::unordered_map<uint64, uint64> g_releaseVeto;  // released member raw guid -> until game ms: no real player
    uint64 GameMsNow() { return uint64(GameTime::GetGameTimeMS().count()); }
    // A real player, or a bot of his (led by a real player): the side a war-band hunts.
    bool RealOrCompanion(Player* target)
    {
        PlayerbotAI* tai = GET_PLAYERBOT_AI(target);
        return !tai || tai->HasGameClientMaster();
    }
    bool TargetVetoHook(Player* bot, Player* target)
    {
        std::lock_guard<std::mutex> lock(g_vetoLock);
        uint64 const raw = bot->GetGUID().GetRawValue();
        if (!g_ambientSet.empty() && g_ambientSet.count(raw) && RealOrCompanion(target))
            return true;  // (ambient world PvP: bots only - a real player's companions belong to him)
        if (!g_releaseVeto.empty())
            if (auto rv = g_releaseVeto.find(raw); rv != g_releaseVeto.end() && rv->second > GameMsNow() &&
                                                   RealOrCompanion(target))
                return true;
        auto it = g_veto.find(bot->GetGUID().GetRawValue());
        return it != g_veto.end() && it->second.first == target->GetGUID().GetRawValue() &&
               it->second.second > GameMsNow();
    }
    void AddVeto(std::vector<ObjectGuid> const& bots, ObjectGuid player, uint64 durationMs)
    {
        uint64 until = GameMsNow() + durationMs;
        std::lock_guard<std::mutex> lock(g_vetoLock);
        for (ObjectGuid const& g : bots)
            g_veto[g.GetRawValue()] = {player.GetRawValue(), until};
    }
    void PruneVeto()
    {
        uint64 now = GameMsNow();
        std::lock_guard<std::mutex> lock(g_vetoLock);
        for (auto it = g_veto.begin(); it != g_veto.end();)
            it = it->second.second <= now ? g_veto.erase(it) : std::next(it);
        for (auto it = g_releaseVeto.begin(); it != g_releaseVeto.end();)
            it = it->second <= now ? g_releaseVeto.erase(it) : std::next(it);
    }
    std::vector<RealPlayerInfo> g_realPlayers;              // snapshot of the last sweep
    uint32 g_formedTotal = 0, g_huntsTotal = 0, g_killsTotal = 0;

    uint64 ZoneKey(uint32 mapId, uint32 zoneId) { return (uint64(mapId) << 32) | zoneId; }

    char const* TeamName(TeamId t) { return t == TEAM_ALLIANCE ? "Alliance" : t == TEAM_HORDE ? "Horde" : "?"; }

    std::string ZoneName(uint32 zoneId)
    {
        if (AreaTableEntry const* a = sAreaTableStore.LookupEntry(zoneId))
            if (a->area_name[0] && *a->area_name[0])
                return a->area_name[0];
        return std::to_string(zoneId);
    }

    void Dbg(std::string const& msg)
    {
        if (cfg.debug)
            LOG_INFO("module", "[Warband] {}", msg);
    }

    void RebuildMemberSet()
    {
        g_memberSet.clear();
        std::unordered_set<uint64> ambient;
        for (auto const& [id, b] : g_bands)
            for (ObjectGuid const& g : b.members)
            {
                g_memberSet.insert(g.GetRawValue());
                if (b.postHunt && !b.relocating && b.state != BandState::Hunting)
                    ambient.insert(g.GetRawValue());
            }
        {
            std::lock_guard<std::mutex> lock(g_vetoLock);
            g_ambientSet.swap(ambient);
        }
        std::lock_guard<std::mutex> lock(g_activeLock);  // copy for map threads (PlayerbotAI::forceActiveHook)
        g_activeSet = g_memberSet;
    }

    uint32 TotalMembers()
    {
        uint32 n = 0;
        for (auto const& [id, b] : g_bands)
            n += uint32(b.members.size());
        return n;
    }

    Band* FindBand(uint32 id)
    {
        auto it = g_bands.find(id);
        return it == g_bands.end() ? nullptr : &it->second;
    }

    // ------------------------------------------------------------------------------------------------ notoriety store
    // One row per real player (characters.guid). Loaded once (first world tick), written asynchronously.
    constexpr char const* NOTO_TABLE = "mod_bot_tactics_warband_notoriety";

    struct NotorietyEntry
    {
        uint32 tier = 0;
        uint32 survived = 0;
        uint32 deaths = 0;
    };

    std::unordered_map<uint32, NotorietyEntry> g_noto;  // guid low -> entry
    bool g_notoLoaded = false;

    void LoadNotoriety()
    {
        g_notoLoaded = true;
        g_noto.clear();
        // Safety net in case the module SQL was not applied (same definition as data/sql/db-characters/base).
        CharacterDatabase.DirectExecute(
            "CREATE TABLE IF NOT EXISTS `mod_bot_tactics_warband_notoriety` ("
            "`guid` INT UNSIGNED NOT NULL, `tier` TINYINT UNSIGNED NOT NULL DEFAULT 0, "
            "`survived` INT UNSIGNED NOT NULL DEFAULT 0, `deaths` INT UNSIGNED NOT NULL DEFAULT 0, "
            "`updated_at` TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP, "
            "PRIMARY KEY (`guid`)) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4");
        QueryResult result =
            CharacterDatabase.Query("SELECT `guid`, `tier`, `survived`, `deaths` FROM `{}`", NOTO_TABLE);
        if (result)
        {
            do
            {
                Field* f = result->Fetch();
                NotorietyEntry e;
                e.tier = f[1].Get<uint8>();
                e.survived = f[2].Get<uint32>();
                e.deaths = f[3].Get<uint32>();
                g_noto[f[0].Get<uint32>()] = e;
            } while (result->NextRow());
        }
        LOG_INFO("module", "[Warband] notoriety: {} entries loaded", uint32(g_noto.size()));
    }

    void SaveNotoriety(uint32 low, NotorietyEntry const& e)
    {
        CharacterDatabase.Execute(
            "REPLACE INTO `mod_bot_tactics_warband_notoriety` (`guid`, `tier`, `survived`, `deaths`, `updated_at`) "
            "VALUES ({}, {}, {}, {}, NOW())",
            low, std::min<uint32>(e.tier, 255), e.survived, e.deaths);
    }

    NotorietyEntry& NotoEntry(ObjectGuid g)
    {
        if (!g_notoLoaded)
            LoadNotoriety();
        return g_noto[g.GetCounter()];
    }

    // Effective tier (clamped to the current MaxTier, 0 when the feature is off).
    uint32 GetTier(ObjectGuid g)
    {
        if (!cfg.notoEnable)
            return 0;
        if (!g_notoLoaded)
            LoadNotoriety();
        auto it = g_noto.find(g.GetCounter());
        return it == g_noto.end() ? 0 : std::min(it->second.tier, cfg.notoMaxTier);
    }

    uint32 TierLevelBonus(uint32 tier) { return std::min(tier * cfg.levelPerTier, cfg.maxLevelBonus); }

    uint32 MaxBotLevel() { return std::min<uint32>(80, sWorld->getIntConfig(CONFIG_MAX_PLAYER_LEVEL)); }

    // Level a band hunting `t` (tier `tier`) is raised to.
    uint8 TierTargetLevel(Player* t, uint32 tier)
    {
        uint32 lvl = std::min<uint32>(t->GetLevel() + TierLevelBonus(tier), MaxBotLevel());
        if (cfg.maxBandLevel)
            lvl = std::min<uint32>(lvl, std::max<uint32>(cfg.maxBandLevel, t->GetLevel()));
        return uint8(lvl);
    }

    // Gear tiers for the empower ceiling: the notoriety tier plus every level the band cap took away
    // (each lost level becomes one more IlvlPerTier step; the MaxItemLevel ceiling still applies).
    uint32 TierGearTiers(Player* t, uint32 tier)
    {
        uint32 wanted = t->GetLevel() + TierLevelBonus(tier);
        uint32 got = TierTargetLevel(t, tier);
        uint32 lost = wanted > got ? wanted - got : 0;
        return tier + (cfg.levelPerTier ? lost / cfg.levelPerTier : lost);
    }

    // The player got away alive from an engaged band. `detail`: the fight in a few words ("band: 3 of 5 dead").
    void NotorietySurvived(Player* t, uint32 bandId, std::string const& why, std::string const& detail,
                           int32* oldOut = nullptr, int32* newOut = nullptr)
    {
        if (!cfg.notoEnable || !t)
            return;
        NotorietyEntry& e = NotoEntry(t->GetGUID());
        uint32 old = std::min(e.tier, cfg.notoMaxTier);
        e.tier = std::min(old + 1, cfg.notoMaxTier);
        if (oldOut) *oldOut = int32(old);
        if (newOut) *newOut = int32(std::min(old + 1, cfg.notoMaxTier));
        ++e.survived;
        SaveNotoriety(t->GetGUID().GetCounter(), e);
        if (IsRealPlayer(t))
            ChatHandler(t->GetSession())
                .SendSysMessage(Acore::StringFormat(
                    "|cffffd700War-band defeated ({})! Notoriety {} -> {}{} (next band: +{} levels, +{} item levels).|r",
                    detail, old, e.tier, e.tier > old ? "" : " (maximum)", TierLevelBonus(e.tier),
                    e.tier * cfg.ilvlPerTier));
        LOG_INFO("module", "[Warband] notoriety {} survived band #{} ({}; {}): tier {} -> {} (survived {}, deaths {})",
                 t->GetName(), bandId, why, detail, old, e.tier, e.survived, e.deaths);
    }

    // A decided fight that leaves the tier as it is (the prey died but his side traded evenly / his companions held,
    // or he lived but his group fell to an intact band). `msg` goes to the player, `why` to the log.
    void NotorietyUnchanged(ObjectGuid g, uint32 bandId, std::string const& msg, std::string const& why)
    {
        if (!cfg.notoEnable || g.IsEmpty())
            return;
        uint32 const tier = GetTier(g);
        Player* t = ObjectAccessor::FindPlayer(g);
        if (t && IsRealPlayer(t))
            ChatHandler(t->GetSession())
                .SendSysMessage(Acore::StringFormat("|cffffd700{}: no notoriety change (stays {}).|r", msg, tier));
        std::string name = t ? t->GetName() : "";
        if (name.empty() && !sCharacterCache->GetCharacterNameByGuid(g, name))
            name = g.ToString();
        LOG_INFO("module", "[Warband] notoriety {}: band #{}, no tier change ({}), stays {}", name, bandId, why, tier);
    }

    // The player was killed by the band. `head`: first sentence of his message ("Your group fell to the war-band
    // (4 of 5 dead, you included)."), `why`: the same for the log.
    void NotorietyKilled(ObjectGuid g, uint32 bandId, std::string const& head, std::string const& why,
                         int32* oldOut = nullptr, int32* newOut = nullptr)
    {
        if (!cfg.notoEnable || g.IsEmpty())
            return;
        NotorietyEntry& e = NotoEntry(g);
        uint32 old = std::min(e.tier, cfg.notoMaxTier);
        e.tier = old > cfg.deathTierLoss ? old - cfg.deathTierLoss : 0;
        if (oldOut) *oldOut = int32(old);
        if (newOut) *newOut = int32(e.tier);
        ++e.deaths;
        SaveNotoriety(g.GetCounter(), e);
        Player* t = ObjectAccessor::FindPlayer(g);
        if (t && IsRealPlayer(t))
            ChatHandler(t->GetSession())
                .SendSysMessage(Acore::StringFormat(
                    "|cffffd700{} Notoriety {} -> {} (next band: +{} levels). No band will hunt you for {} min.|r",
                    head, old, e.tier, TierLevelBonus(e.tier), cfg.targetCooldownMin));
        std::string name = t ? t->GetName() : "";
        if (name.empty() && !sCharacterCache->GetCharacterNameByGuid(g, name))
            name = g.ToString();
        LOG_INFO("module", "[Warband] notoriety {} killed by band #{} ({}): tier {} -> {} (survived {}, deaths {})",
                 name, bandId, why, old, e.tier, e.survived, e.deaths);
    }

    // ------------------------------------------------------------------------------------------------ BotChat event file
    // BotTactics.Warband.EventFile: one JSON object per line (engage / outcome of player hunts) for BotChat.lua, path
    // relative to the worldserver working directory. Written from the world thread only (OnUpdate / commands).
    // Kept tiny: the file starts over once it passes 256 KB (the Lua reader resets when the file shrinks).
    std::string JsonEsc(std::string const& s)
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

    char const* ClassNameOf(uint8 c)
    {
        static char const* const names[] = {"?",       "Warrior", "Paladin", "Hunter", "Rogue", "Priest",
                                            "Death Knight", "Shaman", "Mage",  "Warlock", "?",     "Druid"};
        return c < 12 ? names[c] : "?";
    }

    void WriteBandEvent(std::string const& line)
    {
        if (cfg.eventFile.empty())
            return;
        static bool warned = false;
        std::error_code ec;
        uintmax_t size = std::filesystem::file_size(cfg.eventFile, ec);
        bool const restart = !ec && size > 256 * 1024;
        std::ofstream f(cfg.eventFile, restart ? (std::ios::out | std::ios::trunc) : (std::ios::out | std::ios::app));
        if (!f)
        {
            if (!warned)
                LOG_ERROR("module", "[Warband] cannot write the event file {}", cfg.eventFile);
            warned = true;
            return;
        }
        f << line << '\n';
    }

    struct BandSummary
    {
        uint32 size = 0;
        uint32 alive = 0;
        uint32 lvlMin = 0;
        uint32 lvlMax = 0;
        std::string classes;  // "2 Hunters, Priest, Rogue"
    };

    BandSummary SummarizeBand(Band const& b)
    {
        BandSummary s;
        std::map<std::string, uint32> cls;
        for (ObjectGuid const& g : b.members)
            if (Player* p = ObjectAccessor::FindPlayer(g))
            {
                ++s.size;
                if (p->IsAlive())
                    ++s.alive;
                uint32 l = p->GetLevel();
                s.lvlMin = s.lvlMin ? std::min(s.lvlMin, l) : l;
                s.lvlMax = std::max(s.lvlMax, l);
                ++cls[ClassNameOf(p->getClass())];
            }
        for (auto const& [n, c] : cls)
            s.classes += (s.classes.empty() ? "" : ", ") + (c > 1 ? std::to_string(c) + " " + n + "s" : n);
        return s;
    }

    std::string JoinNames(std::vector<std::string> const& v)
    {
        std::string s;
        for (std::string const& n : v)
            s += (s.empty() ? "" : ", ") + n;
        return s;
    }

    std::string BandEventHead(char const* type, Band const& b, Player* prey, BandSummary const& s)
    {
        return Acore::StringFormat(
            "{{\"t\":{},\"type\":\"{}\",\"band\":{},\"team\":\"{}\",\"target\":\"{}\",\"targetLevel\":{},\"zone\":\"{}\","
            "\"size\":{},\"alive\":{},\"lvlMin\":{},\"lvlMax\":{},\"classes\":\"{}\"",
            uint64(std::time(nullptr)), type, b.id, b.team == TEAM_ALLIANCE ? "Alliance" : "Horde",
            JsonEsc(prey ? prey->GetName() : ""), prey ? uint32(prey->GetLevel()) : 0u,
            JsonEsc(prey ? ZoneName(prey->GetZoneId()) : ""), s.size, s.alive, s.lvlMin, s.lvlMax, JsonEsc(s.classes));
    }

    // ------------------------------------------------------------------------------------------------ checks
    bool AreaFlagsForbid(uint32 id)
    {
        AreaTableEntry const* a = sAreaTableStore.LookupEntry(id);
        return a && (a->IsSanctuary() || (a->flags & AREA_FLAG_CAPITAL));
    }

    // Outdoor, open-world, not a city/sanctuary, not prohibited by playerbots or our blacklist.
    bool LocationAllowed(Player* p)
    {
        Map* map = p->GetMap();
        if (!map || map->Instanceable() || map->IsBattlegroundOrArena())
            return false;
        uint32 zone = p->GetZoneId(), area = p->GetAreaId();
        if (cfg.zoneBlacklist.count(zone) || cfg.zoneBlacklist.count(area))
            return false;
        if (AreaFlagsForbid(zone) || AreaFlagsForbid(area))
            return false;
        if (p->pvpInfo.IsInNoPvPArea)
            return false;
        return !sPlayerbotAIConfig.IsPvpProhibited(zone, area);
    }

    bool Busy(Player* p)
    {
        return !p->IsInWorld() || p->IsBeingTeleported() || p->IsInFlight() || p->InBattleground() || p->InArena() ||
               p->InBattlegroundQueue() || p->IsUsingLfg();
    }

    // An idle random bot that may be pulled into a band.
    bool IsIdleCandidate(Player* p)
    {
        PlayerbotAI* ai = GET_PLAYERBOT_AI(p);
        if (!ai || IsSelfBot(p) || !sRandomPlayerbotMgr.IsRandomBot(p))
            return false;
        if (ai->GetMaster() || p->GetGroup() || g_memberSet.count(p->GetGUID().GetRawValue()))
            return false;
        if (!p->IsAlive() || p->IsInCombat() || Busy(p) || p->duel || p->HasUnitState(UNIT_STATE_ROOT))
            return false;
        if (p->GetLevel() < cfg.minLevel)
            return false;
        if (BotTactics::GetPvpOverride(p->GetGUID()) >= 0)  // bench / gate duels own it
            return false;
        if (ai->HasStrategy("stay", BOT_STATE_NON_COMBAT))  // gate duels crowd
            return false;
        return LocationAllowed(p);
    }

    bool IsHealer(Player* p) { return PlayerbotAI::IsHeal(p, true); }

    // Band roles by class + talent tree (AiFactory::GetPlayerSpecTab: the tree with the most points of the ACTIVE
    // talent group; PvpLoadout builds the PvP group from the same tree, so the role is the same before and after the
    // PvP switch). Plate classes count as tanks only in a tank tree (live: Ret / Unholy / Arms were logged "tank").
    // Feral druids are cat DPS in PvP (the PvP premade of the feral tree is a cat build).
    enum class Role : uint8
    {
        Healer,
        Tank,
        Melee,
        Caster,
        Hunter
    };
    constexpr uint8 RoleBit(Role r) { return uint8(1u << uint8(r)); }
    constexpr uint8 R_HEAL = RoleBit(Role::Healer), R_TANK = RoleBit(Role::Tank), R_MELEE = RoleBit(Role::Melee),
                    R_CASTER = RoleBit(Role::Caster), R_HUNTER = RoleBit(Role::Hunter);

    Role RoleOf(Player* p)
    {
        uint8 const tab = AiFactory::GetPlayerSpecTab(p);
        switch (p->getClass())
        {
            case CLASS_WARRIOR: return tab == 2 ? Role::Tank : Role::Melee;
            case CLASS_PALADIN: return tab == 0 ? Role::Healer : tab == 1 ? Role::Tank : Role::Melee;
            case CLASS_HUNTER: return Role::Hunter;
            case CLASS_ROGUE: return Role::Melee;
            case CLASS_PRIEST: return tab == 2 ? Role::Caster : Role::Healer;
            case CLASS_DEATH_KNIGHT: return tab == 0 ? Role::Tank : Role::Melee;
            case CLASS_SHAMAN: return tab == 0 ? Role::Caster : tab == 1 ? Role::Melee : Role::Healer;
            case CLASS_MAGE:
            case CLASS_WARLOCK: return Role::Caster;
            case CLASS_DRUID: return tab == 0 ? Role::Caster : tab == 1 ? Role::Melee : Role::Healer;
        }
        return Role::Melee;
    }

    // Specs of the S / A tiers of the 3v3 tier list (guides/arena-3v3-comp-tierlist.txt): Arms, Ret, Holy Paladin,
    // MM, Sub, Disc, Shadow, Unholy, all three shaman trees, Frost Mage, Affliction / Destruction, all three druid trees.
    bool StrongSpec(Player* p)
    {
        uint8 const tab = AiFactory::GetPlayerSpecTab(p);
        switch (p->getClass())
        {
            case CLASS_WARRIOR: return tab == 0;
            case CLASS_PALADIN: return tab == 0 || tab == 2;
            case CLASS_HUNTER: return tab == 1;
            case CLASS_ROGUE: return tab == 2;
            case CLASS_PRIEST: return tab == 0 || tab == 2;
            case CLASS_DEATH_KNIGHT: return tab == 2;
            case CLASS_SHAMAN: return true;
            case CLASS_MAGE: return tab == 2;
            case CLASS_WARLOCK: return tab == 0 || tab == 2;
            case CLASS_DRUID: return true;
        }
        return false;
    }

    bool IsTankish(Player* p) { return RoleOf(p) == Role::Tank; }

    float BandAvgLevel(Band const& b)
    {
        uint32 sum = 0, n = 0;
        for (ObjectGuid const& g : b.members)
            if (Player* p = ObjectAccessor::FindPlayer(g))
            {
                sum += p->GetLevel();
                ++n;
            }
        return n ? float(sum) / float(n) : 0.0f;
    }

    void LevelSpan(Band const& b, uint32& lo, uint32& hi)
    {
        lo = 255;
        hi = 0;
        for (ObjectGuid const& g : b.members)
            if (Player* p = ObjectAccessor::FindPlayer(g))
            {
                lo = std::min<uint32>(lo, p->GetLevel());
                hi = std::max<uint32>(hi, p->GetLevel());
            }
        if (lo > hi)
            lo = hi = 0;
    }

    // ------------------------------------------------------------------------------------------------ AI setup
    void SuppressRandomBotUpdate(PlayerbotAI* ai)
    {
        if (AiObjectContext* ctx = ai->GetAiObjectContext())
            if (Value<bool>* v = ctx->GetValue<bool>("random bot update"))
                v->Set(false);
    }

    // Re-applied every sweep: ResetStrategies (talent change, duel accept, ...) may wipe our changes.
    void ApplyMemberAI(Band& b, Player* p, Player* leader, bool initial)
    {
        PlayerbotAI* ai = GET_PLAYERBOT_AI(p);
        if (!ai)
            return;
        SuppressRandomBotUpdate(ai);
        bool isLeader = p == leader;
        if (!isLeader && ai->GetMaster() != leader)
            ai->SetMaster(leader);
        if (initial)
        {
            {
                std::lock_guard<std::mutex> lock(g_vetoLock);  // a band fights for itself again
                g_releaseVeto.erase(p->GetGUID().GetRawValue());
            }
            ai->ResetStrategies();  // leader: grind + new rpg (own leader); member: follow the master
            if (!isLeader)
                ai->ChangeStrategy("+follow,-lfg,-bg", BOT_STATE_NON_COMBAT);
            else
                ai->ChangeStrategy("-lfg,-bg", BOT_STATE_NON_COMBAT);
            ai->Reset();
            PvpLoadout::Track(p, "warband");  // PvP talents + glyphs while in the band (BotTactics.PvpLoadout)
        }
        else
        {
            if (!isLeader && !ai->HasStrategy("follow", BOT_STATE_NON_COMBAT))
                ai->ChangeStrategy("+follow", BOT_STATE_NON_COMBAT);
            if (ai->HasStrategy("lfg", BOT_STATE_NON_COMBAT))
                ai->ChangeStrategy("-lfg", BOT_STATE_NON_COMBAT);
            if (ai->HasStrategy("bg", BOT_STATE_NON_COMBAT))
                ai->ChangeStrategy("-bg", BOT_STATE_NON_COMBAT);
        }
        // A hunter band waiting at its gathering point / closing in does not grind (the leader would walk off).
        bool const holdGrind = b.state == BandState::Hunting ||
                               (!b.forPlayer.IsEmpty() && !b.postHunt && b.state != BandState::Resting);
        if (isLeader && holdGrind && ai->HasStrategy("grind", BOT_STATE_NON_COMBAT))
            ai->ChangeStrategy("-grind", BOT_STATE_NON_COMBAT);  // don't stop for mobs on the way
        // Locked to the band (Warband.LockMembers). Live 2026-11-08 members left their bands on their own:
        //  - "group" strategy: "leave far away" (random trigger) leaves a bot-led group for good when the bot is a
        //    SOLO grouper (20% of random bots), when its level differs from the leader's by more than 4 (empowered
        //    leader at 77, refill recruits at 70-74), or at 2 x RpgDistance from it; the leader's "invite nearby"
        //    pulls strangers into the band's group;
        //  - members' own rpg / quest / grind / travel walk them away from the leader they should follow.
        // ResetStrategies() on release restores all of them.
        if (cfg.lockMembers)
        {
            static char const* const memberOff[] = {"new rpg", "rpg", "quest", "grind", "travel", "explore"};
            if (ai->HasStrategy("group", BOT_STATE_NON_COMBAT))
                ai->ChangeStrategy("-group", BOT_STATE_NON_COMBAT);
            if (!isLeader)
                for (char const* s : memberOff)
                    if (ai->HasStrategy(s, BOT_STATE_NON_COMBAT))
                        ai->ChangeStrategy(std::string("-") + s, BOT_STATE_NON_COMBAT);
        }
        // No lone aggression inside a band: stock "pvp" makes each bot charge any enemy player it sees (live: a
        // stealthed rogue ran ahead and died alone). The coordinator engages for the whole band; members still
        // defend themselves through normal combat. ResetStrategies() on release restores it.
        // Exception: a band roaming after its hunt fights enemy BOTS on its own (ambient world PvP; real players are
        // vetoed for its members by TargetVetoHook).
        bool const ambient = cfg.roamAmbientPvp && b.postHunt && !b.relocating && b.state != BandState::Hunting;
        if (ambient && !ai->HasStrategy("pvp", BOT_STATE_NON_COMBAT))
            ai->ChangeStrategy("+pvp", BOT_STATE_NON_COMBAT);
        else if (!ambient && ai->HasStrategy("pvp", BOT_STATE_NON_COMBAT))
            ai->ChangeStrategy("-pvp", BOT_STATE_NON_COMBAT);
        // Offensive cooldowns: the class "boost" strategies fire on a player "current target" (set on engage).
        // Default on for most bots; make sure (warrior / DK have no "boost" strategy).
        if (cfg.team.enable && cfg.team.boost && p->getClass() != CLASS_WARRIOR &&
            p->getClass() != CLASS_DEATH_KNIGHT && !ai->HasStrategy("boost", BOT_STATE_COMBAT))
            ai->ChangeStrategy("+boost", BOT_STATE_COMBAT);
        if (cfg.useBtPvp && !b.overridden.count(p->GetGUID()) && BotTactics::GetPvpOverride(p->GetGUID()) < 0)
        {
            BotTactics::SetPvpOverride(p->GetGUID(), sConfigMgr->GetOption<bool>("BotTactics.Brain.Melee", false) && sConfigMgr->GetOption<bool>("BotTactics.Warband.BrainMelee", true) ? 2 : 1); // 2 = melee specs too (override 1 = stage 1 only)
            b.overridden.insert(p->GetGUID());
        }
    }

    // Undo everything for one bot (still online or not).
    void ReleaseMember(Band& b, ObjectGuid guid, Player* p)
    {
        if (b.overridden.erase(guid))
            BotTactics::SetPvpOverride(guid, -1);
        // Back to random-bot life: its stock world PvP would pick the band's prey (or any real player near) on its own
        // - alone, and an empowered member is still up to 8 levels over him. Self-defence stays.
        bool const empowered = b.empowered.count(guid) != 0;
        if (uint32 const vetoMin = empowered ? cfg.releaseVetoEmpoweredMin : cfg.releaseVetoMin)
        {
            std::lock_guard<std::mutex> lock(g_vetoLock);
            uint64& until = g_releaseVeto[guid.GetRawValue()];
            until = std::max(until, GameMsNow() + uint64(vetoMin) * MINUTE * IN_MILLISECONDS);
        }
        if (!p)
            return;
        Dbg(Acore::StringFormat("#{} releases {} (lvl {}{}): no fight on real players for {} min", b.id, p->GetName(),
                                p->GetLevel(), empowered ? ", empowered" : "",
                                empowered ? cfg.releaseVetoEmpoweredMin : cfg.releaseVetoMin));
        PlayerbotAI* ai = GET_PLAYERBOT_AI(p);
        if (!ai)
            return;
        if (ai->GetMaster() && GET_PLAYERBOT_AI(ai->GetMaster()))  // bot master = our leader
            ai->SetMaster(nullptr);
        ai->rpgInfo.ChangeToIdle();
        ai->ResetStrategies();
        PvpLoadout::Track(p, "warband release");  // PvE talents back once nothing else needs PvP
    }

    void FlagPlayer(Player* p)
    {
        if (!p || !p->IsAlive() || p->IsGameMaster())
            return;
        // Same as being hit by / hitting an enemy: flagged now, the flag drops 5 min after leaving combat (friendly
        // area). Hostile territory keeps it anyway.
        p->UpdatePvP(true);
    }

    // ------------------------------------------------------------------------------------------------ empowerment
    float AvgEquippedIlvl(Player* p)
    {
        uint32 sum = 0, n = 0;
        for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
        {
            if (slot == EQUIPMENT_SLOT_BODY || slot == EQUIPMENT_SLOT_TABARD)
                continue;
            if (Item* it = p->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                if (ItemTemplate const* proto = it->GetTemplate())
                {
                    sum += proto->ItemLevel;
                    ++n;
                }
        }
        return n ? float(sum) / float(n) : 0.0f;
    }

    // Player::GiveLevel without the SMSG_LEVELUP_INFO packet and without OnPlayerLevelChanged: the packet makes the
    // bot run "auto maintenance on levelup", which queues a teleport for level (the member would leave the band),
    // and the hook drives level-bracket resets and the zone fill relocation. Health/mana keep their percentage.
    void RaiseLevelQuietly(Player* p, uint8 level)
    {
        if (level <= p->GetLevel())
            return;
        float hpPct = p->GetMaxHealth() ? float(p->GetHealth()) / float(p->GetMaxHealth()) : 1.0f;
        float mpPct = p->GetMaxPower(POWER_MANA) ? float(p->GetPower(POWER_MANA)) / float(p->GetMaxPower(POWER_MANA)) : 1.0f;

        if (Guild* guild = p->GetGuild())
            guild->UpdateMemberData(p, GUILD_MEMBER_DATA_LEVEL, level);

        PlayerLevelInfo info;
        sObjectMgr->GetPlayerLevelInfo(p->getRace(true), p->getClass(), level, &info);
        PlayerClassLevelInfo classInfo;
        sObjectMgr->GetPlayerClassLevelInfo(p->getClass(), level, &classInfo);

        p->SetUInt32Value(PLAYER_NEXT_LEVEL_XP, sObjectMgr->GetXPForLevel(level));
        p->SetUInt32Value(PLAYER_XP, 0);
        p->_ApplyAllLevelScaleItemMods(false);
        p->SetLevel(level);
        p->UpdateSkillsForLevel();
        for (uint8 i = STAT_STRENGTH; i < MAX_STATS; ++i)
            p->SetCreateStat(Stats(i), info.stats[i]);
        p->SetCreateHealth(classInfo.basehealth);
        p->SetCreateMana(classInfo.basemana);
        p->InitTalentForLevel();
        p->InitTaxiNodesForLevel();
        p->InitGlyphsForLevel();
        p->UpdateAllStats();
        p->UpdateSkillsToMaxSkillsForLevel();
        p->_ApplyAllLevelScaleItemMods(true);
        if (p->IsAlive())
        {
            p->SetHealth(std::max<uint32>(1, uint32(float(p->GetMaxHealth()) * hpPct)));
            if (p->GetMaxPower(POWER_MANA))
                p->SetPower(POWER_MANA, uint32(float(p->GetMaxPower(POWER_MANA)) * mpPct));
        }
        if (Pet* pet = p->GetPet())
            pet->SynchronizeLevelWithOwner();
    }

    // Raise to targetLevel (if below), learn the new spells/talents like the bot's own level-up handler would, and
    // re-roll the gear with the random-bot ilvl ceiling raised by tier * IlvlPerTier. Returns a log fragment.
    std::string EmpowerMember(Player* p, uint8 targetLevel, uint32 tier)
    {
        // A new member still on its PvE talents switches first: the talent refill and the gear roll below then work
        // on the PvP talent group (resilience-weighted gear, PlayerbotFactory IsSpecPvp).
        PvpLoadout::SwitchIfNeeded(p, "warband");
        uint32 oldLevel = p->GetLevel();
        float oldIlvl = AvgEquippedIlvl(p);
        bool raised = false;
        if (oldLevel < targetLevel)
        {
            RaiseLevelQuietly(p, targetLevel);
            raised = true;
            PlayerbotFactory factory(p, targetLevel);
            factory.InitClassSpells();
            factory.InitAvailableSpells();
            // same as AutoMaintenanceOnLevelupAction::AutoPickTalents (the PvP talent group keeps its PvP premade)
            if (!PlayerbotFactory::RefillPvpSpecTalents(p))
                factory.InitTalentsTree(true, true, true);
            factory.InitPetTalents();
        }

        // Gear: same parameters random bots are rolled with (Playerbots.RandomGearQualityLimit / ScoreLimit), the
        // ceiling raised per tier. Below the level cap the ceiling rarely binds (items are taken from the
        // required-level window), so the gain there comes from the new level; at the cap it is the ceiling.
        uint32 quality = sPlayerbotAIConfig.RandomGearQualityLimit > 0 ? uint32(sPlayerbotAIConfig.RandomGearQualityLimit)
                                                                        : uint32(ITEM_QUALITY_RARE);
        // Base = the bot's own random-gear ceiling (its Playerbots.RandomGearItemLevelBands band, else
        // RandomGearScoreLimit), raised per tier, never above BotTactics.Warband.MaxItemLevel (nor
        // Playerbots.GearMaxItemLevel, which the factory enforces itself).
        uint32 baseCap = PlayerbotFactory::RandomBotItemLevelCap(p);
        uint32 cap = baseCap ? baseCap + tier * cfg.ilvlPerTier : 0;
        if (cfg.maxItemLevel && (cap == 0 || cap > cfg.maxItemLevel))
            cap = cfg.maxItemLevel;
        // Full re-gear (strip + roll, as the "autogear reset" command does) when the level changed or the raised
        // ceiling matters; otherwise only upgrades (incremental: a slot changes when the new item is 1.2x better).
        bool full = raised || p->GetLevel() >= MaxBotLevel();
        if (full)
        {
            PlayerbotFactory::DestroyEquippedGear(p);
            PlayerbotFactory::AutoGear(p, quality, cap, false, sPlayerbotAIConfig.TwoRoundsGearInit);
        }
        else
            PlayerbotFactory::AutoGear(p, quality, cap, true);

        return Acore::StringFormat("{} lvl {}->{} ilvl {:.0f}->{:.0f} (cap {}, {})", p->GetName(), oldLevel,
                                   p->GetLevel(), oldIlvl, AvgEquippedIlvl(p), cap ? std::to_string(cap) : "none",
                                   full ? "full" : "upgrade");
    }

    struct EmpowerJob
    {
        uint32 bandId;
        ObjectGuid guid;
        uint8 level;
        uint32 tier;
    };
    std::deque<EmpowerJob> g_empowerQueue;

    // One member per world tick (PlayerbotFactory work is a few ms per bot). Jobs of bands that stopped hunting or
    // of members that left are dropped; dead members (cannot equip) wait while the hunt lasts.
    void ProcessEmpowerQueue()
    {
        size_t budget = g_empowerQueue.size();
        while (budget-- && !g_empowerQueue.empty())
        {
            EmpowerJob job = g_empowerQueue.front();
            g_empowerQueue.pop_front();
            Band* b = FindBand(job.bandId);
            if (!b || b->state != BandState::Hunting ||
                std::find(b->members.begin(), b->members.end(), job.guid) == b->members.end())
                continue;
            Player* p = ObjectAccessor::FindPlayer(job.guid);
            if (!p || !p->IsInWorld() || p->IsBeingTeleported() || p->InBattleground() || !p->GetSession() ||
                p->GetSession()->IsLoggingOut())
                continue;
            if (!p->IsAlive())
            {
                g_empowerQueue.push_back(job);  // retry when resurrected
                continue;
            }
            std::string what = EmpowerMember(p, job.level, job.tier);
            if (Player* leader = ObjectAccessor::FindPlayer(b->leader))
                ApplyMemberAI(*b, p, leader, false);
            LOG_INFO("module", "[Warband] notoriety: #{} empowered (tier {}): {}", b->id, job.tier, what);
            return;
        }
    }

    // Before a band engages: empower now every queued member of band b that is alive, in the world and out of
    // combat (the queue normally finishes within a few world ticks of the commit; this closes the gap for good).
    // Returns the number of queued jobs of b still left for alive members (in combat / teleporting).
    uint32 FlushEmpowerFor(Band& b)
    {
        uint32 left = 0;
        Player* leader = ObjectAccessor::FindPlayer(b.leader);
        for (auto it = g_empowerQueue.begin(); it != g_empowerQueue.end();)
        {
            if (it->bandId != b.id)
            {
                ++it;
                continue;
            }
            Player* p = ObjectAccessor::FindPlayer(it->guid);
            bool member = std::find(b.members.begin(), b.members.end(), it->guid) != b.members.end();
            if (!member || !p || !p->IsInWorld() || !p->GetSession() || p->GetSession()->IsLoggingOut())
            {
                it = g_empowerQueue.erase(it);
                continue;
            }
            if (!p->IsAlive())  // dead members do not fight: they do not hold the band (queue retries them)
            {
                ++it;
                continue;
            }
            if (p->IsInCombat() || p->IsBeingTeleported() || p->InBattleground())
            {
                ++left;
                ++it;
                continue;
            }
            EmpowerJob job = *it;
            it = g_empowerQueue.erase(it);
            std::string what = EmpowerMember(p, job.level, job.tier);
            if (leader)
                ApplyMemberAI(b, p, leader, false);
            LOG_INFO("module", "[Warband] notoriety: #{} empowered (tier {}, before engaging): {}", b.id, job.tier, what);
        }
        return left;
    }

    // ------------------------------------------------------------------------------------------------ dissolve
    void EndHunt(Band& b, std::string const& reason, bool success, bool judge = true);

    // judge = false: administrative end (command, feature off, shutdown) - no notoriety change.
    void Dissolve(uint32 id, std::string const& reason, bool judge = true)
    {
        Band* bp = FindBand(id);
        if (!bp)
            return;
        Band& b = *bp;

        // A band that falls apart while hunting a player ends the hunt first (the prey survived it).
        if (b.state == BandState::Hunting && !b.targetPlayer.IsEmpty())
            EndHunt(b, "band dissolved: " + reason, false, judge);

        // End a mutual band fight cleanly.
        for (auto& [oid, o] : g_bands)
            if (o.targetBand == id)
            {
                o.targetBand = 0;
                o.state = BandState::Resting;
                o.restUntilMs = g_now + uint64(cfg.bandRestMin) * MINUTE * IN_MILLISECONDS;
                if (Player* ol = ObjectAccessor::FindPlayer(o.leader))
                    if (PlayerbotAI* ai = GET_PLAYERBOT_AI(ol))
                    {
                        ai->rpgInfo.ChangeToIdle();
                        if (!ai->HasStrategy("grind", BOT_STATE_NON_COMBAT))
                            ai->ChangeStrategy("+grind", BOT_STATE_NON_COMBAT);
                    }
            }

        // Disband the group if it is still ours (leader is the group leader).
        Group* grp = nullptr;
        for (ObjectGuid const& g : b.members)
            if (Player* p = ObjectAccessor::FindPlayer(g))
                if (Group* pg = p->GetGroup())
                    if (pg->GetLeaderGUID() == b.leader && !pg->isBGGroup() && !pg->isBFGroup() && !pg->isLFGGroup())
                    {
                        grp = pg;
                        break;
                    }
        if (grp)
            grp->Disband();  // deletes the group

        for (ObjectGuid const& g : b.members)
            ReleaseMember(b, g, ObjectAccessor::FindPlayer(g));
        for (ObjectGuid const& g : b.overridden)
            BotTactics::SetPvpOverride(g, -1);

        LOG_INFO("module", "[Warband] #{} {} dissolved in {} ({} members, {} min old): {}", b.id, TeamName(b.team),
                 ZoneName(b.zoneId), uint32(b.members.size()), uint32((g_now - b.bornMs) / MINUTE / IN_MILLISECONDS),
                 reason);
        BtTeam::Withdraw(id);
        g_bands.erase(id);
        RebuildMemberSet();
    }

    void DissolveAll(std::string const& reason)
    {
        std::vector<uint32> ids;
        for (auto const& [id, b] : g_bands)
            ids.push_back(id);
        for (uint32 id : ids)
            Dissolve(id, reason, false);
        g_empowerQueue.clear();
    }

    // ------------------------------------------------------------------------------------------------ formation
    char const* RoleName(Player* p)
    {
        switch (RoleOf(p))
        {
            case Role::Healer: return "healer";
            case Role::Tank: return "tank";
            case Role::Melee: return "melee";
            case Role::Caster: return "caster";
            case Role::Hunter: return "hunter";
        }
        return "?";
    }

    // "Name lvl Class role[*]" for the logs (* = a strong spec of the tier list).
    std::string MemberDesc(Player* p)
    {
        return Acore::StringFormat("{} {} {} {}{}", p->GetName(), p->GetLevel(), ClassNameOf(p->getClass()), RoleName(p),
                                   StrongSpec(p) ? "*" : "");
    }

    // ---- sight: the client sees nothing beyond the map's visibility range; nearer, terrain (vmap LoS) hides.
    bool SeenBy(Player* r, uint32 mapId, float x, float y, float z)
    {
        if (!r || !r->IsInWorld() || r->GetMapId() != mapId)
            return false;
        float const d = r->GetExactDist(x, y, z);
        if (d >= r->GetMap()->GetVisibilityRange() + 10.0f)
            return false;
        if (d < cfg.hideMinYards)
            return true;
        return r->GetMap()->isInLineOfSight(r->GetPositionX(), r->GetPositionY(), r->GetPositionZ() + 2.0f, x, y,
                                            z + 2.0f, r->GetPhaseMask(), LINEOFSIGHT_CHECK_VMAP,
                                            VMAP::ModelIgnoreFlags::Nothing);
    }

    // Not on any real player's screen (snapshot of the last sweep).
    bool HiddenFromReals(uint32 mapId, float x, float y, float z)
    {
        for (RealPlayerInfo const& rp : g_realPlayers)
            if (rp.mapId == mapId && SeenBy(ObjectAccessor::FindPlayer(rp.guid), mapId, x, y, z))
                return false;
        return true;
    }

    bool HiddenFromReals(Player* p)
    {
        return HiddenFromReals(p->GetMapId(), p->GetPositionX(), p->GetPositionY(), p->GetPositionZ());
    }

    float NearestRealYards(uint32 mapId, float x, float y, float z)
    {
        float best = 1e9f;
        for (RealPlayerInfo const& rp : g_realPlayers)
            if (rp.mapId == mapId)
                if (Player* r = ObjectAccessor::FindPlayer(rp.guid); r && r->IsInWorld() && r->GetMapId() == mapId)
                    best = std::min(best, r->GetExactDist(x, y, z));
        return best;
    }

    // A spot on the ground of `from`'s zone, minD..maxD from it (direction baseAng +- spread), not in water, not in a
    // city / sanctuary / blacklisted area, out of every real player's sight and at least minRealYards from each.
    // Spots `from` has no LoS to (behind terrain) are preferred; a spot hidden by distance alone is the fallback.
    bool FindSpot(Player* from, float minD, float maxD, float baseAng, float spread, float minRealYards, float& ox,
                  float& oy, float& oz)
    {
        Map* map = from->GetMap();
        if (!map)
            return false;
        uint32 const phase = from->GetPhaseMask(), zone = from->GetZoneId(), mapId = from->GetMapId();
        bool haveFallback = false;
        for (uint32 i = 0; i < 40; ++i)
        {
            float const ang = baseAng + frand(-spread, spread);
            float const d = frand(minD, maxD);
            float const x = from->GetPositionX() + std::cos(ang) * d;
            float const y = from->GetPositionY() + std::sin(ang) * d;
            if (!Acore::IsValidMapCoord(x, y))
                continue;
            float const z = map->GetHeight(phase, x, y, from->GetPositionZ() + 100.0f, true, 300.0f);
            if (z <= INVALID_HEIGHT + 1.0f)
                continue;
            if (map->IsInWater(phase, x, y, z, 2.0f) || map->GetZoneId(phase, x, y, z) != zone)
                continue;
            uint32 const area = map->GetAreaId(phase, x, y, z);
            if (AreaFlagsForbid(area) || cfg.zoneBlacklist.count(area))
                continue;
            if (minRealYards > 0.0f && NearestRealYards(mapId, x, y, z) < minRealYards)
                continue;
            if (!HiddenFromReals(mapId, x, y, z))
                continue;
            bool const behindTerrain =
                !map->isInLineOfSight(from->GetPositionX(), from->GetPositionY(), from->GetPositionZ() + 2.0f, x, y,
                                      z + 2.0f, phase, LINEOFSIGHT_CHECK_VMAP, VMAP::ModelIgnoreFlags::Nothing);
            if (behindTerrain || !haveFallback)
            {
                ox = x;
                oy = y;
                oz = z;
                haveFallback = true;
            }
            if (behindTerrain)
                return true;
        }
        return haveFallback;
    }

    // Teleport a band member to (x, y, z) + a few yards (ground height of the offset spot).
    void PlaceAt(Player* p, float x, float y, float z, float o)
    {
        float px = x + frand(-4.0f, 4.0f), py = y + frand(-4.0f, 4.0f), pz = z;
        float gz = p->GetMap()->GetHeight(p->GetPhaseMask(), px, py, z + 10.0f, true, 30.0f);
        if (gz > INVALID_HEIGHT + 1.0f && std::fabs(gz - z) < 8.0f)
            pz = gz;
        else
        {
            px = x;
            py = y;
        }
        p->NearTeleportTo(px, py, pz + 0.5f, o);
    }

    // ---- composition by the prey's notoriety tier (BotTactics.Warband.Composition.*)
    struct Slot
    {
        uint8 roles;
        bool strong;  // a strong spec preferred (tiers 6..8)
    };

    // Tier 0-2: no slots (random, caps only). 3-5: healer + 2 melee (one may be the tank) + 2 ranged (casters, or
    // casters / hunters). 6-8: healer + 2 strong melee + 2 strong casters / hunters, no tank; tier 8 sometimes
    // (DoubleHealerPct) 2 healers + 3 DPS.
    std::vector<Slot> CompositionPlan(uint32 tier, uint32 size)
    {
        std::vector<Slot> plan;
        if (!cfg.composition || tier <= 2)
            return plan;
        uint8 const ranged = R_CASTER | R_HUNTER;
        if (tier <= 5)
        {
            uint8 const r = urand(0, 1) ? uint8(R_CASTER) : ranged;
            plan = {{R_HEAL, false}, {uint8(R_MELEE | R_TANK), false}, {R_MELEE, false}, {r, false}, {r, false}};
        }
        else if (tier >= 8 && urand(1, 100) <= cfg.doubleHealerPct)
            plan = {{R_HEAL, true}, {R_HEAL, true}, {R_MELEE, true}, {ranged, true}, {uint8(R_MELEE | ranged), true}};
        else
            plan = {{R_HEAL, true}, {R_MELEE, true}, {R_MELEE, true}, {ranged, true}, {ranged, true}};
        if (plan.size() > size)
            plan.resize(size);
        return plan;
    }

    // Up to `want` of `cand` (in order of preference) for a band that already has `existing`: plan slots first
    // (strong specs first where asked), then whatever is left - a healer if there is none, DPS, a 2nd healer, and a
    // tank only as the last resort. Never more than 1 tank or 2 healers.
    std::vector<Player*> PickComposition(std::vector<Player*> const& cand, std::vector<Player*> const& existing,
                                         uint32 want, uint32 tier)
    {
        std::vector<Player*> picks;
        std::vector<Slot> plan = CompositionPlan(tier, cfg.bandSize);
        std::vector<bool> filled(plan.size(), false);
        std::unordered_map<Player*, Role> roles;
        auto roleOf = [&roles](Player* p)
        {
            auto it = roles.find(p);
            return it != roles.end() ? it->second : (roles[p] = RoleOf(p));
        };
        uint32 tanks = 0, healers = 0;
        auto count = [&](Player* p)
        {
            Role r = roleOf(p);
            tanks += r == Role::Tank ? 1 : 0;
            healers += r == Role::Healer ? 1 : 0;
        };
        auto slotFor = [&](Player* p, bool strongOnly) -> int
        {
            for (size_t i = 0; i < plan.size(); ++i)
                if (!filled[i] && (plan[i].roles & RoleBit(roleOf(p))) && (!strongOnly || !plan[i].strong || StrongSpec(p)))
                    return int(i);
            return -1;
        };
        for (Player* e : existing)
        {
            count(e);
            int i = slotFor(e, true);
            if (i < 0)
                i = slotFor(e, false);
            if (i >= 0)
                filled[i] = true;
        }
        std::unordered_set<Player*> used;
        auto capOk = [&](Player* c)
        {
            Role r = roleOf(c);
            return !(r == Role::Tank && tanks >= 1) && !(r == Role::Healer && healers >= 2);
        };
        auto take = [&](Player* c)
        {
            picks.push_back(c);
            used.insert(c);
            count(c);
        };
        for (bool strict : {true, false})
            for (size_t i = 0; i < plan.size() && picks.size() < want; ++i)
            {
                if (filled[i])
                    continue;
                for (Player* c : cand)
                    if (!used.count(c) && (plan[i].roles & RoleBit(roleOf(c))) && (!strict || !plan[i].strong || StrongSpec(c)) &&
                        capOk(c))
                    {
                        take(c);
                        filled[i] = true;
                        break;
                    }
            }
        auto isDps = [&](Player* c)
        {
            Role r = roleOf(c);
            return r == Role::Melee || r == Role::Caster || r == Role::Hunter;
        };
        if (!healers)
            for (Player* c : cand)
                if (picks.size() < want && !used.count(c) && roleOf(c) == Role::Healer)
                {
                    take(c);
                    break;
                }
        bool const preferStrong = tier >= 6 && cfg.composition;
        for (bool strong : {true, false})
        {
            if (strong && !preferStrong)
                continue;
            for (Player* c : cand)
                if (picks.size() < want && !used.count(c) && isDps(c) && (!strong || StrongSpec(c)))
                    take(c);
        }
        for (Player* c : cand)
            if (picks.size() < want && !used.count(c) && roleOf(c) == Role::Healer && capOk(c))
                take(c);
        for (Player* c : cand)
            if (picks.size() < want && !used.count(c) && roleOf(c) == Role::Tank && capOk(c))
                take(c);
        return picks;
    }

    // Refill: add up to `want` idle random bots of the band's team (level within LevelRange of the band's formation
    // level), picked by the composition of its tier. Zone bands: near the leader (GatherRadius). Hunter bands: within
    // PullYards of their prey, taken only where no real player sees them and teleported to the leader while he is
    // out of sight too. Adds them to the group and sets their AI, but does NOT touch b.members (the caller may be
    // iterating it): returns the recruits for the caller to append.
    std::vector<Player*> Recruit(Band& b, Player* leader, Group* grp, uint32 want)
    {
        std::vector<Player*> added;
        uint32 room = cfg.maxBots > TotalMembers() ? cfg.maxBots - TotalMembers() : 0;
        want = std::min(want, room);
        if (!want || !leader->IsInWorld() || grp->IsFull())
            return added;
        uint8 base = b.baseLevel ? b.baseLevel : uint8(leader->GetLevel());
        uint32 minLvl = base > cfg.levelRange ? base - cfg.levelRange : 1;
        uint32 maxLvl = base + cfg.levelRange;

        bool const hunter = !b.forPlayer.IsEmpty();
        Player* prey = hunter ? ObjectAccessor::FindPlayer(b.forPlayer) : nullptr;
        if (prey && (!prey->IsInWorld() || prey->GetMapId() != leader->GetMapId()))
            prey = nullptr;
        bool const leaderHidden = hunter && HiddenFromReals(leader);
        Player* center = hunter && prey && leaderHidden ? prey : leader;
        float const radius = center == prey ? cfg.pullYards : cfg.gatherRadius;

        std::vector<Player*> cand;
        for (auto const& [guid, p] : ObjectAccessor::GetPlayers())
        {
            if (!p || p == leader || p->GetMapId() != leader->GetMapId() || p->GetTeamId() != b.team)
                continue;
            if (p->GetLevel() < minLvl || p->GetLevel() > maxLvl || p->GetExactDist2d(center) > radius)
                continue;
            if (!IsIdleCandidate(p))
                continue;
            if (center == prey && !HiddenFromReals(p))  // would vanish in front of a player
                continue;
            cand.push_back(p);
        }
        if (cand.empty())
            return added;
        std::sort(cand.begin(), cand.end(),
                  [leader](Player* x, Player* y) { return leader->GetExactDist2d(x) < leader->GetExactDist2d(y); });

        std::vector<Player*> existing;
        for (ObjectGuid const& g : b.members)
            if (Player* m = ObjectAccessor::FindPlayer(g))
                existing.push_back(m);

        for (Player* c : PickComposition(cand, existing, want, b.tier))
        {
            if (grp->IsFull() || !grp->AddMember(c))
                continue;
            ApplyMemberAI(b, c, leader, true);
            if (center == prey)
                PlaceAt(c, leader->GetPositionX(), leader->GetPositionY(), leader->GetPositionZ(), leader->GetOrientation());
            else if (cfg.gatherTeleportYards > 0.0f && c->GetExactDist(leader) > cfg.gatherTeleportYards)
                c->NearTeleportTo(leader->GetPositionX() + frand(-3.0f, 3.0f), leader->GetPositionY() + frand(-3.0f, 3.0f),
                                  leader->GetPositionZ() + 0.5f, leader->GetOrientation());
            added.push_back(c);
        }
        return added;
    }

    // Append recruits to the band, log them and send the band back to Gathering (the hunt waits for them).
    void AdoptRecruits(Band& b, std::vector<Player*> const& recruits, char const* why)
    {
        if (recruits.empty())
            return;
        std::string names;
        for (Player* p : recruits)
        {
            b.members.push_back(p->GetGUID());
            if (!names.empty())
                names += ", ";
            names += MemberDesc(p);
        }
        RebuildMemberSet();
        if (b.state == BandState::Roaming)
            b.state = BandState::Gathering;
        b.gatherStartMs = g_now;
        LOG_INFO("module", "[Warband] #{} {} recruited {} ({}): {}, now {}/{} (hunts at {})", b.id, TeamName(b.team),
                 uint32(recruits.size()), why, names, uint32(b.members.size()), cfg.bandSize, cfg.minHuntSize);
    }

    // Build a band from candidates (all same team, same map). seedOrder: seeds tried in this order.
    bool FormBand(std::vector<Player*> const& candidates, std::vector<Player*> const& seedOrder, std::string const& why)
    {
        if (candidates.size() < MIN_BAND)
            return false;
        uint32 room = cfg.maxBots > TotalMembers() ? cfg.maxBots - TotalMembers() : 0;
        uint32 want = std::min(cfg.bandSize, room);
        if (want < MIN_BAND)
            return false;

        Player* bestSeed = nullptr;
        std::vector<Player*> bestNeigh;
        uint32 tries = 0;
        for (Player* seed : seedOrder)
        {
            if (++tries > 40)
                break;
            std::vector<Player*> neigh;
            for (Player* c : candidates)
            {
                if (c == seed || c->GetMapId() != seed->GetMapId())
                    continue;
                if (std::abs(int32(c->GetLevel()) - int32(seed->GetLevel())) > int32(cfg.levelRange))
                    continue;
                if (seed->GetExactDist2d(c) > cfg.gatherRadius)
                    continue;
                neigh.push_back(c);
            }
            if (neigh.size() > bestNeigh.size())
            {
                bestSeed = seed;
                bestNeigh = std::move(neigh);
            }
            if (bestNeigh.size() + 1 >= want)
                break;
        }
        if (!bestSeed || bestNeigh.size() + 1 < MIN_BAND)
            return false;

        Player* leader = bestSeed;
        std::sort(bestNeigh.begin(), bestNeigh.end(),
                  [leader](Player* a, Player* b) { return leader->GetExactDist2d(a) < leader->GetExactDist2d(b); });

        // Composition: zone bands have no prey, so tier 0 (random, at most 1 tank and 2 healers, a healer first).
        std::vector<Player*> picked = PickComposition(bestNeigh, {leader}, want - 1, 0);
        if (picked.size() + 1 < MIN_BAND)
            return false;

        Group* grp = new Group();
        if (!grp->Create(leader))
        {
            delete grp;
            return false;
        }
        sGroupMgr->AddGroup(grp);

        Band b;
        b.id = g_nextBandId++;
        b.team = leader->GetTeamId();
        b.mapId = leader->GetMapId();
        b.zoneId = leader->GetZoneId();
        b.leader = leader->GetGUID();
        b.members.push_back(leader->GetGUID());
        for (Player* m : picked)
            if (grp->AddMember(m))
                b.members.push_back(m->GetGUID());
        if (b.members.size() < MIN_BAND)
        {
            grp->Disband();
            return false;
        }
        b.state = BandState::Gathering;
        b.bornMs = g_now;
        b.dieAtMs = g_now + uint64(urand(cfg.lifetimeMin, cfg.lifetimeMax)) * MINUTE * IN_MILLISECONDS;
        b.nextEvalMs = g_now + uint64(cfg.huntEvalSec) * IN_MILLISECONDS;

        std::string names;
        uint32 lo = 255, hi = 0;
        for (ObjectGuid const& g : b.members)
        {
            Player* p = ObjectAccessor::FindPlayer(g);
            if (!p)
                continue;
            ApplyMemberAI(b, p, leader, true);
            if (p != leader && cfg.gatherTeleportYards > 0.0f && p->GetExactDist(leader) > cfg.gatherTeleportYards)
                p->NearTeleportTo(leader->GetPositionX() + frand(-3.0f, 3.0f), leader->GetPositionY() + frand(-3.0f, 3.0f),
                                  leader->GetPositionZ() + 0.5f, leader->GetOrientation());
            lo = std::min<uint32>(lo, p->GetLevel());
            hi = std::max<uint32>(hi, p->GetLevel());
            if (!names.empty())
                names += ", ";
            names += MemberDesc(p);
        }
        b.baseLevel = uint8(leader->GetLevel());
        b.gatherStartMs = g_now;
        LOG_INFO("module", "[Warband] #{} {} formed in {} ({}), {}/{} members{}, lvl {}-{}, life {} min, leader {}: {}",
                 b.id, TeamName(b.team), ZoneName(b.zoneId), why, uint32(b.members.size()), cfg.bandSize,
                 b.members.size() < cfg.minHuntSize ? " (recruiting before it hunts)" : "", lo, hi,
                 uint32((b.dieAtMs - g_now) / MINUTE / IN_MILLISECONDS), leader->GetName(), names);
        ++g_formedTotal;
        g_bands[b.id] = std::move(b);
        RebuildMemberSet();
        return true;
    }

    uint32 BandsInZone(uint32 mapId, uint32 zoneId, TeamId team)
    {
        uint32 n = 0;
        for (auto const& [id, b] : g_bands)
            if (b.mapId == mapId && b.zoneId == zoneId && b.team == team)
                ++n;
        return n;
    }

    // Candidates of `team` in (map, zone) with level within [minLvl, maxLvl].
    std::vector<Player*> CollectCandidates(uint32 mapId, uint32 zoneId, TeamId team, uint32 minLvl, uint32 maxLvl)
    {
        std::vector<Player*> out;
        for (auto const& [guid, p] : ObjectAccessor::GetPlayers())
        {
            if (!p || p->GetMapId() != mapId || p->GetZoneId() != zoneId || p->GetTeamId() != team)
                continue;
            if (p->GetLevel() < minLvl || p->GetLevel() > maxLvl)
                continue;
            if (IsIdleCandidate(p))
                out.push_back(p);
        }
        return out;
    }

    void TryFormInZone(uint32 mapId, uint32 zoneId, TeamId team, uint8 refLevel)
    {
        if (BandsInZone(mapId, zoneId, team) >= cfg.maxBandsPerZone)
            return;
        uint32 minLvl = refLevel > cfg.levelRange ? refLevel - cfg.levelRange : 1;
        uint32 maxLvl = refLevel + cfg.levelRange;
        std::vector<Player*> cand = CollectCandidates(mapId, zoneId, team, minLvl, maxLvl);
        if (cand.size() < MIN_BAND)
        {
            Dbg(Acore::StringFormat("{} {}: only {} idle candidates lvl {}-{}", TeamName(team), ZoneName(zoneId),
                                    uint32(cand.size()), minLvl, maxLvl));
            return;
        }
        std::vector<Player*> seeds = cand;
        for (size_t i = seeds.size(); i > 1; --i)
            std::swap(seeds[i - 1], seeds[urand(0, uint32(i - 1))]);
        if (!FormBand(cand, seeds, Acore::StringFormat("ref lvl {}", refLevel)))
            Dbg(Acore::StringFormat("{} {}: {} candidates but no cluster of {} within {} yd", TeamName(team),
                                    ZoneName(zoneId), uint32(cand.size()), MIN_BAND, cfg.gatherRadius));
    }

    void FormationPass()
    {
        // zone -> real players there (the ones that make bots active)
        std::unordered_map<uint64, std::vector<RealPlayerInfo const*>> zones;
        for (RealPlayerInfo const& rp : g_realPlayers)
            zones[ZoneKey(rp.mapId, rp.zoneId)].push_back(&rp);

        for (auto it = g_zoneNextForm.begin(); it != g_zoneNextForm.end();)
            it = zones.count(it->first) ? std::next(it) : g_zoneNextForm.erase(it);

        for (auto const& [key, players] : zones)
        {
            uint64 intervalMs = uint64(cfg.formIntervalSec) * IN_MILLISECONDS;
            auto nf = g_zoneNextForm.find(key);
            if (nf == g_zoneNextForm.end())
            {
                g_zoneNextForm[key] = g_now + uint64(intervalMs * frand(0.5f, 1.5f));
                continue;
            }
            if (g_now < nf->second)
                continue;
            nf->second = g_now + uint64(intervalMs * frand(0.5f, 1.5f));

            Player* any = ObjectAccessor::FindPlayer(players.front()->guid);
            if (!any || !LocationAllowed(any))
                continue;  // the player stands in a city / sanctuary / blacklisted zone

            for (TeamId team : {TEAM_ALLIANCE, TEAM_HORDE})
            {
                if (urand(1, 100) > cfg.formChancePct)
                    continue;
                if (TotalMembers() + MIN_BAND > cfg.maxBots)
                    return;
                // Level reference: a real player of the other faction if there is one (the band's prey).
                std::vector<RealPlayerInfo const*> refs;
                for (RealPlayerInfo const* rp : players)
                    if (rp->team != team)
                        refs.push_back(rp);
                if (refs.empty())
                {
                    if (!cfg.alliedBands)  // a band of the player's own faction: no prey here, no visible purpose
                        continue;
                    refs = players;
                }
                RealPlayerInfo const* ref = refs[urand(0, uint32(refs.size() - 1))];
                TryFormInZone(ref->mapId, ref->zoneId, team, ref->level);
            }
        }
    }

    // ------------------------------------------------------------------------------------------------ hunter formation
    bool PlayerHuntable(Player* t);
    bool InSafeHub(Player* t);

    uint32 HuntersFor(ObjectGuid g)
    {
        uint32 n = 0;
        for (auto const& [id, b] : g_bands)
            if ((b.forPlayer == g && !b.postHunt) || (b.state == BandState::Hunting && b.targetPlayer == g))
                ++n;
        return n;
    }

    // Hunter formation (Warband.Formation = hunter): a band of the prey's enemy faction, level-matched to him, put
    // together from idle random bots within PullYards of him that no real player sees, by the composition of his
    // notoriety tier, and teleported to a gathering point GatherMinYards..GatherMaxYards from him that no real player
    // sees (behind terrain preferred). It then hunts him (EvaluateHunt) once together. Formation needs BandSize bots.
    bool FormHunterBand(Player* prey, std::string const& why, std::string* fail = nullptr)
    {
        auto failed = [&](std::string const& msg)
        {
            if (fail)
                *fail = msg;
            Dbg(Acore::StringFormat("no band for {}: {}", prey->GetName(), msg));
            return false;
        };
        uint32 room = cfg.maxBots > TotalMembers() ? cfg.maxBots - TotalMembers() : 0;
        if (room < cfg.bandSize)
            return failed(Acore::StringFormat("MaxBots ({}/{})", TotalMembers(), cfg.maxBots));
        TeamId const team = prey->GetTeamId() == TEAM_ALLIANCE ? TEAM_HORDE : TEAM_ALLIANCE;
        float gx, gy, gz;
        if (!FindSpot(prey, cfg.gatherMinYards, cfg.gatherMaxYards, frand(0.0f, 6.2831853f), 3.14159265f, 0.0f,
                      gx, gy, gz))
            return failed("no hidden gathering point");
        uint32 const lvl = prey->GetLevel();
        uint32 const minLvl = std::max<uint32>(cfg.minLevel, lvl > cfg.levelRange ? lvl - cfg.levelRange : 1);
        uint32 const maxLvl = lvl + cfg.levelRange;
        std::vector<Player*> cand;
        for (auto const& [guid, p] : ObjectAccessor::GetPlayers())
        {
            if (!p || p->GetMapId() != prey->GetMapId() || p->GetTeamId() != team)
                continue;
            if (p->GetLevel() < minLvl || p->GetLevel() > maxLvl || p->GetExactDist2d(prey) > cfg.pullYards)
                continue;
            if (!IsIdleCandidate(p) || !HiddenFromReals(p))
                continue;
            cand.push_back(p);
        }
        if (cand.size() < cfg.bandSize)
            return failed(Acore::StringFormat("{} idle hidden {} bots lvl {}-{} within {:.0f} yd", uint32(cand.size()),
                                              TeamName(team), minLvl, maxLvl, cfg.pullYards));
        std::sort(cand.begin(), cand.end(),
                  [gx, gy](Player* a, Player* b) { return a->GetExactDist2d(gx, gy) < b->GetExactDist2d(gx, gy); });
        uint32 const tier = GetTier(prey->GetGUID());
        std::vector<Player*> picks = PickComposition(cand, {}, cfg.bandSize, tier);
        if (picks.size() < cfg.bandSize)
            return failed(Acore::StringFormat("composition found {} of {}", uint32(picks.size()), cfg.bandSize));

        // Leader: a DPS (the healer stays in the middle of the band).
        auto li = std::find_if(picks.begin(), picks.end(), [](Player* p) { return RoleOf(p) != Role::Healer; });
        Player* leader = li != picks.end() ? *li : picks.front();
        Group* grp = new Group();
        if (!grp->Create(leader))
        {
            delete grp;
            return failed("group create failed");
        }
        sGroupMgr->AddGroup(grp);

        Band b;
        b.id = g_nextBandId++;
        b.team = team;
        b.mapId = prey->GetMapId();
        b.zoneId = prey->GetZoneId();
        b.leader = leader->GetGUID();
        b.forPlayer = prey->GetGUID();
        b.tier = tier;
        b.hasGather = true;
        b.gx = gx;
        b.gy = gy;
        b.gz = gz;
        b.members.push_back(leader->GetGUID());
        for (Player* m : picks)
            if (m != leader && grp->AddMember(m))
                b.members.push_back(m->GetGUID());
        if (b.members.size() < cfg.bandSize)
        {
            grp->Disband();
            return failed("group add failed");
        }
        b.state = BandState::Gathering;
        b.bornMs = g_now;
        b.dieAtMs = g_now + uint64(urand(cfg.lifetimeMin, cfg.lifetimeMax)) * MINUTE * IN_MILLISECONDS;
        b.nextEvalMs = 0;
        b.baseLevel = uint8(lvl);
        b.gatherStartMs = g_now;

        float const o = std::atan2(prey->GetPositionY() - gy, prey->GetPositionX() - gx);
        std::string names;
        uint32 lo = 255, hi = 0;
        for (ObjectGuid const& g : b.members)
        {
            Player* p = ObjectAccessor::FindPlayer(g);
            if (!p)
                continue;
            ApplyMemberAI(b, p, leader, true);
            PlaceAt(p, gx, gy, gz, o);
            lo = std::min<uint32>(lo, p->GetLevel());
            hi = std::max<uint32>(hi, p->GetLevel());
            names += (names.empty() ? "" : ", ") + MemberDesc(p);
        }
        if (PlayerbotAI* ai = GET_PLAYERBOT_AI(leader))
            ai->rpgInfo.ChangeToIdle();
        bool const behind = !prey->GetMap()->isInLineOfSight(prey->GetPositionX(), prey->GetPositionY(),
                                                              prey->GetPositionZ() + 2.0f, gx, gy, gz + 2.0f,
                                                              prey->GetPhaseMask(), LINEOFSIGHT_CHECK_VMAP,
                                                              VMAP::ModelIgnoreFlags::Nothing);
        LOG_INFO("module",
                 "[Warband] #{} {} formed for {} (lvl {}, notoriety {}) in {} ({}), {} members lvl {}-{}, gathering {:.0f} yd "
                 "from him ({}), leader {}: {}",
                 b.id, TeamName(team), prey->GetName(), lvl, tier, ZoneName(b.zoneId), why, uint32(b.members.size()), lo,
                 hi, prey->GetExactDist(gx, gy, gz), behind ? "behind terrain" : "out of view range", leader->GetName(),
                 names);
        ++g_formedTotal;
        g_bands[b.id] = std::move(b);
        RebuildMemberSet();
        return true;
    }

    // Ping-pong: every real player in the open world gets a band of the enemy faction once his hunt cooldown
    // (TargetCooldownMin, set at the end of every hunt) has run out; the band of his previous hunt (roaming
    // elsewhere) is released first. At most MaxHuntBandsPerPlayer bands hunt / wait for him at a time.
    void HunterFormationPass()
    {
        for (auto it = g_playerNextForm.begin(); it != g_playerNextForm.end();)
            it = std::any_of(g_realPlayers.begin(), g_realPlayers.end(),
                             [&it](RealPlayerInfo const& rp) { return rp.guid.GetRawValue() == it->first; })
                     ? std::next(it)
                     : g_playerNextForm.erase(it);
        for (RealPlayerInfo const& rp : g_realPlayers)
        {
            uint64 const raw = rp.guid.GetRawValue();
            uint64 const intervalMs = uint64(cfg.formIntervalSec) * IN_MILLISECONDS;
            auto nf = g_playerNextForm.find(raw);
            if (nf == g_playerNextForm.end())
            {
                g_playerNextForm[raw] = g_now + uint64(intervalMs * frand(0.5f, 1.5f));
                continue;
            }
            if (g_now < nf->second)
                continue;
            Player* t = ObjectAccessor::FindPlayer(rp.guid);
            if (!t || t->GetLevel() < cfg.minLevel || !PlayerHuntable(t) || InSafeHub(t))
                continue;  // checked again on the next sweep
            if (HuntersFor(rp.guid) >= cfg.maxHuntBandsPerPlayer)
                continue;
            auto cd = g_playerCooldown.find(raw);
            if (cd != g_playerCooldown.end() && cd->second > g_now)
                continue;
            auto died = g_playerDiedToBand.find(raw);
            if (died != g_playerDiedToBand.end() && g_now - died->second < RECENT_DEATH_MS)
                continue;
            nf->second = g_now + uint64(intervalMs * frand(0.5f, 1.5f));
            if (urand(1, 100) > cfg.formChancePct)
                continue;
            // The previous band of this player (roaming elsewhere since its hunt) is released now.
            std::vector<uint32> old;
            for (auto const& [id, b] : g_bands)
                if (b.forPlayer == rp.guid && b.postHunt)
                    old.push_back(id);
            for (uint32 id : old)
                Dissolve(id, "released: a new band forms for its prey", false);
            FormHunterBand(t, "hunt cooldown over");
        }
    }

    // ------------------------------------------------------------------------------------------------ hunting
    bool PlayerHuntable(Player* t)
    {
        return t && t->IsInWorld() && t->IsAlive() && !t->HasPlayerFlag(PLAYER_FLAGS_GHOST) && !t->IsInFlight() &&
               !t->IsBeingTeleported() && !t->IsGameMaster() && t->isGMVisible() && LocationAllowed(t);
    }

    bool PlayerTargetedByBand(ObjectGuid g, uint32 exceptBand)
    {
        for (auto const& [id, b] : g_bands)
            if (id != exceptBand && b.state == BandState::Hunting && b.targetPlayer == g)
                return true;
        return false;
    }

    // Safe hub (resting / sanctuary / guard, flight master, innkeeper or spirit healer within SafeHub.Radius). The
    // coordinator runs on the world thread, so it only reads the cache that the player's own map thread refreshes
    // (BotTacticsSafeHubPlayer below); it never searches a grid itself.
    std::atomic<bool> g_safeHubWanted{false};  // refresh the real players' cache only while bands exist

    bool InSafeHub(Player* t)
    {
        return cfg.safeHubEnable && t && ai::pvp::safehub::Peek(t->GetGUID(), 3 * cfg.safeHubCacheMs);
    }

    void WarnPlayer(Player* t, std::string const& msg)
    {
        if (!cfg.warnTarget || !t || !IsRealPlayer(t))
            return;
        ChatHandler(t->GetSession()).SendSysMessage(msg);
    }

    // Target's group (real players and their bots) nearby: flag them and warn the real ones.
    void FlagAndWarnTargetGroup(Player* t, std::string const& warnMsg, bool warn)
    {
        std::vector<Player*> list{t};
        if (Group* g = t->GetGroup())
            for (GroupReference* ref = g->GetFirstMember(); ref; ref = ref->next())
                if (Player* m = ref->GetSource())
                    if (m != t && m->IsInWorld() && m->GetMapId() == t->GetMapId() && m->GetExactDist(t) < 100.0f)
                        list.push_back(m);
        for (Player* m : list)
        {
            if (cfg.flagTarget)
                FlagPlayer(m);
            if (warn)
                WarnPlayer(m, warnMsg);
        }
    }

    // reactive (non-empty: why): a fight the band did not pick (the player or his group attacked it, or it hit them
    // first on its own) - an engaged hunt from this moment, no empowerment (the band is already fighting), no
    // "spotted you" warning; outcome, cooldown and dissolve as for any engaged hunt.
    void CommitPlayer(Band& b, Player* leader, Player* t, bool forced, std::string const& reactive = "")
    {
        // A band roaming after its hunt that gets into a new fight is a hunting band again.
        bool const wasAmbient = b.postHunt;
        b.afterHunt = false;
        b.postHunt = false;
        b.relocating = false;
        if (wasAmbient)
            RebuildMemberSet();
        if (!reactive.empty())
        {
            b.state = BandState::Hunting;
            b.targetPlayer = t->GetGUID();
            b.targetBand = 0;
            b.forced = false;
            b.engaged = true;
            b.regroupStartMs = 0;
            b.regrouped = true;
            b.huntStartMs = g_now;
            b.lastSteerMs = 0;
            b.lastFlagMs = g_now;
            b.hubSinceMs = 0;
            b.hubHeld = false;
            b.preyStruckMs = g_now;  // he is fighting us: the safe-hub rule treats it as defending
            b.empowerHoldMs = 0;
            // No re-gear in the middle of a fight: drop jobs left from an earlier (approaching) hunt.
            for (auto it = g_empowerQueue.begin(); it != g_empowerQueue.end();)
                if (it->bandId == b.id)
                {
                    b.empowered.erase(it->guid);
                    it = g_empowerQueue.erase(it);
                }
                else
                    ++it;
            g_playerCooldown[t->GetGUID().GetRawValue()] =
                g_now + uint64(cfg.targetCooldownMin) * MINUTE * IN_MILLISECONDS;
            FlagAndWarnTargetGroup(t, "", false);
            for (ObjectGuid const& g : b.members)
                if (Player* p = ObjectAccessor::FindPlayer(g))
                    FlagPlayer(p);
            ++g_huntsTotal;
            LOG_INFO("module", "[Warband] #{} {} fights player {} (lvl {}, notoriety {}) in {}, {:.0f} yd: {}", b.id,
                     TeamName(b.team), t->GetName(), t->GetLevel(), GetTier(t->GetGUID()), ZoneName(t->GetZoneId()),
                     leader->GetExactDist(t), reactive);
            return;
        }
        b.state = BandState::Hunting;
        b.targetPlayer = t->GetGUID();
        b.targetBand = 0;
        b.forced = forced;
        b.engaged = false;
        b.regroupStartMs = 0;
        b.regrouped = false;
        b.paceSinceMs = 0;
        b.pulledTotal = 0;
        b.huntStartMs = g_now;
        b.lastSteerMs = 0;
        b.lastFlagMs = g_now;
        b.hubSinceMs = 0;
        b.hubHeld = false;
        b.preyStruckMs = 0;
        b.empowerHoldMs = 0;
        g_playerCooldown[t->GetGUID().GetRawValue()] =
            g_now + uint64(cfg.targetCooldownMin) * MINUTE * IN_MILLISECONDS;

        // Notoriety: empower the members (queued, one per world tick) and announce the band's resulting level.
        uint32 tier = GetTier(t->GetGUID());
        uint8 targetLevel = tier ? TierTargetLevel(t, tier) : 0;
        uint32 sum = 0, n = 0, queued = 0;
        for (ObjectGuid const& g : b.members)
            if (Player* p = ObjectAccessor::FindPlayer(g))
            {
                sum += std::max<uint32>(p->GetLevel(), targetLevel);
                ++n;
                if (tier && !b.empowered.count(g))
                {
                    b.empowered.insert(g);
                    g_empowerQueue.push_back({b.id, g, targetLevel, TierGearTiers(t, tier)});
                    ++queued;
                }
            }
        uint32 shownLevel = n ? (sum + n / 2) / n : leader->GetLevel();
        std::string warn = tier ? Acore::StringFormat("|cffff2020A {} war-band (level {}, notoriety {}) has spotted you!|r",
                                                      TeamName(b.team), shownLevel, tier)
                                : Acore::StringFormat("|cffff2020A {} war-band (level {}) has spotted you!|r",
                                                      TeamName(b.team), shownLevel);
        FlagAndWarnTargetGroup(t, warn, true);
        for (ObjectGuid const& g : b.members)
            if (Player* p = ObjectAccessor::FindPlayer(g))
                FlagPlayer(p);  // fair: the prey may strike first
        ++g_huntsTotal;
        LOG_INFO("module", "[Warband] #{} {} hunts player {} (lvl {}, notoriety {}) in {}, {:.0f} yd{}", b.id,
                 TeamName(b.team), t->GetName(), t->GetLevel(), tier, ZoneName(t->GetZoneId()),
                 leader->GetExactDist(t), forced ? " (forced)" : "");
        if (tier)
            LOG_INFO("module",
                     "[Warband] notoriety: #{} empowering {} member(s) for {} (tier {}): level {} (+{} over the player), "
                     "ilvl ceiling +{}",
                     b.id, queued, t->GetName(), tier, uint32(targetLevel), int32(targetLevel) - int32(t->GetLevel()),
                     TierGearTiers(t, tier) * cfg.ilvlPerTier);
    }

    void CommitBand(Band& b, Player* leader, Band& o)
    {
        auto start = [](Band& x, uint32 otherId)
        {
            x.afterHunt = false;
            x.state = BandState::Hunting;
            x.targetPlayer = ObjectGuid::Empty;
            x.targetBand = otherId;
            x.forced = false;
            x.engaged = false;
            x.regroupStartMs = 0;
            x.regrouped = false;
            x.huntStartMs = g_now;
            x.lastSteerMs = 0;
            x.lastFlagMs = g_now;
            for (ObjectGuid const& g : x.members)
                if (Player* p = ObjectAccessor::FindPlayer(g))
                    FlagPlayer(p);
        };
        start(b, o.id);
        if (o.state != BandState::Hunting)
            start(o, b.id);  // they notice and come at us
        ++g_huntsTotal;
        Player* ol = ObjectAccessor::FindPlayer(o.leader);
        LOG_INFO("module", "[Warband] #{} {} hunts band #{} {} in {}, {:.0f} yd", b.id, TeamName(b.team), o.id,
                 TeamName(o.team), ZoneName(b.zoneId), ol ? leader->GetExactDist(ol) : -1.0f);
    }

    // ------------------------------------------------------------------------------------------------ fight outcome
    // Companions = members of the prey's group (other than the prey). Only those that fought the band count: a
    // contact (damage either way, ProcessContacts) or, sampled every second while engaged, a band member as their
    // victim / attacker or targeting them. A bot standing far away or out of combat never "saves" the player.
    bool InPreyGroup(Player* tp, Player* c)
    {
        return tp && c && c != tp && tp->GetGroup() && c->GetGroup() == tp->GetGroup();
    }

    void NoteParticipants(Band& b, Player* tp, std::vector<Player*> const& own)
    {
        if (!tp || own.empty())
            return;
        Group* g = tp->GetGroup();
        if (!g)
            return;
        auto isOwn = [&own](Unit* u) { return u && std::find(own.begin(), own.end(), u) != own.end(); };
        for (GroupReference* ref = g->GetFirstMember(); ref; ref = ref->next())
        {
            Player* c = ref->GetSource();
            if (!c || c == tp || !c->IsInWorld() || !c->IsAlive() || c->GetMapId() != own.front()->GetMapId() ||
                c->GetTeamId() == b.team)
                continue;
            bool fought = c->IsInCombat() && isOwn(c->GetVictim());
            for (Player* p : own)
            {
                if (fought)
                    break;
                fought = p->GetVictim() == c;
                if (!fought)
                    for (Unit* a : p->getAttackers())
                        if (a && a->GetCharmerOrOwnerPlayerOrPlayerItself() == c)
                        {
                            fought = true;
                            break;
                        }
            }
            if (fought)
                b.preyParts[c->GetGUID().GetRawValue()] = g_now;
        }
    }

    struct FightTally
    {
        uint32 groupN = 0, groupDead = 0;  // fighting companions (not the prey)
        uint32 bandN = 0, bandDead = 0;
        std::vector<std::string> deadNames;  // dead companions
    };

    // Counted at the decision. Dead companions count if they fought the band at any time in this hunt; living ones
    // only if they fought it within ParticipateSec of `refMs` (the prey's death, or now when he is alive) or later.
    FightTally TallyFight(Band const& b, uint64 refMs)
    {
        FightTally t;
        uint64 const prey = b.targetPlayer.GetRawValue();
        for (auto const& [raw, ms] : b.preyParts)
        {
            if (raw == prey)
                continue;
            Player* c = ObjectAccessor::FindPlayer(ObjectGuid(raw));
            if (!c || !c->IsInWorld())
                continue;
            bool const dead = !c->IsAlive();
            if (!dead && ms + cfg.participateMs < refMs)
                continue;
            ++t.groupN;
            if (dead)
            {
                ++t.groupDead;
                t.deadNames.push_back(c->GetName());
            }
        }
        for (ObjectGuid const& g : b.members)
            if (Player* p = ObjectAccessor::FindPlayer(g))
            {
                ++t.bandN;
                t.bandDead += p->IsAlive() ? 0 : 1;
            }
        return t;
    }

    bool PctAtLeast(uint32 part, uint32 whole, uint32 pct) { return whole && part * 100 >= pct * whole; }

    void EndHunt(Band& b, std::string const& reason, bool success, bool judge)
    {
        if (b.state != BandState::Hunting)
            return;
        // The prey died to this band: whatever ends the settle phase (companions dead / gone, time up, retreat,
        // band wiped or dissolved, prey logged out), the hunt is a kill and the tally decides the notoriety.
        bool const preyDead = b.preyDeadAtMs != 0 && !b.targetPlayer.IsEmpty();
        if (preyDead)
            success = true;
        // BotChat event (decided player hunts only): band summary and focus names before they are cleared
        bool const wantEvent = !cfg.eventFile.empty() && judge && !b.targetPlayer.IsEmpty() && (b.engaged || success);
        BandSummary evSum;
        std::string evFocus, evFocusList;
        if (wantEvent)
        {
            evSum = SummarizeBand(b);
            if (Player* fp = b.focus.IsEmpty() ? nullptr : ObjectAccessor::FindPlayer(b.focus))
                evFocus = fp->GetName();
            evFocusList = JoinNames(b.focusNames);
            // A fight decided before HuntTick wrote its "engage" line (e.g. the player attacked and died / won
            // within a second or two): write it now, so every win / loss line has its engage line before it.
            if (!b.engageEventSent)
            {
                b.engageEventSent = true;
                uint32 const tier = GetTier(b.targetPlayer);
                WriteBandEvent(BandEventHead("engage", b, ObjectAccessor::FindPlayer(b.targetPlayer), evSum) +
                               Acore::StringFormat(",\"focus\":\"{}\",\"tier\":{},\"levelBonus\":{}}}",
                                                   JsonEsc(b.firstFocusName), tier, TierLevelBonus(tier)));
            }
        }
        int32 tierOld = -1, tierNew = -1;
        // Team plan off (map threads stop seeing a focus within the next bot update).
        BtTeam::Withdraw(b.id);
        b.focus = ObjectGuid::Empty;
        b.ccTarget = ObjectGuid::Empty;
        b.reachableAtMs.clear();
        b.returnTo = ObjectGuid::Empty;
        b.returnUntilMs = 0;
        b.burstUntilGameMs = 0;
        b.peeler = ObjectGuid::Empty;
        b.peelTarget = ObjectGuid::Empty;
        b.ccBots.clear();
        b.nextFocusEvalMs = 0;
        b.engagedAtMs = 0;
        b.openerDone = false;
        b.openerUntilGameMs = 0;
        if (!b.targetPlayer.IsEmpty())
        {
            g_playerCooldown[b.targetPlayer.GetRawValue()] =
                g_now + uint64(cfg.targetCooldownMin) * MINUTE * IN_MILLISECONDS;
            uint64 const preyRaw = b.targetPlayer.GetRawValue();
            uint64 const deathMs = preyDead ? b.preyDeadAtMs : g_now;
            if (success)
                g_playerDiedToBand[preyRaw] = deathMs;
            // Owner 2026-11-12: one death = at most one tier lost, even when two bands hunted him at once.
            bool repeatDeath = false;
            if (success)
            {
                auto const it = g_deathTierTaken.find(preyRaw);
                uint64 const gap = it == g_deathTierTaken.end()  ? ~uint64(0)
                                   : deathMs > it->second         ? deathMs - it->second
                                                                  : it->second - deathMs;
                repeatDeath = gap < 60 * IN_MILLISECONDS;
            }
            // Notoriety (owner 2026-11-16), only for hunts where the band engaged; counted after the settle phase:
            //   prey dead, his side killed >= BandDeadPct of the band            -> no change (an even trade)
            //   prey dead, >= GroupDeadPct of his fighting companions dead (or solo) -> DeathTierLoss
            //   prey dead, his companions held                                    -> no change
            //   prey alive, >= SurviveGroupDeadPct of his companions dead, band below BandDeadPct -> DeathTierLoss
            //   prey alive otherwise (band wiped / fled / dissolved / timed out)  -> +1
            // Target offline / dead of something else -> no change (judge = false).
            FightTally const tally = TallyFight(b, deathMs);
            std::string verdict;
            if (judge && cfg.notoEnable && (success || b.engaged))
            {
                std::string const bandStr = Acore::StringFormat("{} of {} band members", tally.bandDead, tally.bandN);
                std::string const groupStr =
                    Acore::StringFormat("{} of {} fighting companions dead", tally.groupDead, tally.groupN);
                bool const bandBroken = PctAtLeast(tally.bandDead, tally.bandN, cfg.bandDeadPct);
                if (success && repeatDeath)
                {
                    verdict = "repeat";
                    LOG_INFO("module",
                             "[Warband] notoriety: #{} killed its prey, no tier loss (same death already counted)", b.id);
                }
                else if (success && bandBroken)
                {
                    verdict = "even";
                    NotorietyUnchanged(
                        b.targetPlayer, b.id,
                        Acore::StringFormat("You fell, but {} killed {}", tally.groupN ? "your group" : "you", bandStr),
                        Acore::StringFormat("prey killed, but his side killed {}; {}", bandStr, groupStr));
                }
                else if (success && (!tally.groupN || PctAtLeast(tally.groupDead, tally.groupN, cfg.groupDeadPct)))
                {
                    verdict = "loss";
                    g_deathTierTaken[preyRaw] = deathMs;
                    std::string const head =
                        tally.groupN
                            ? Acore::StringFormat("Your group fell to the war-band ({} of {} dead, you included).",
                                                  tally.groupDead + 1, tally.groupN + 1)
                            : std::string("You fell to the war-band.");
                    NotorietyKilled(b.targetPlayer, b.id, head,
                                    Acore::StringFormat("{}; band lost {}", tally.groupN ? groupStr : "solo", bandStr),
                                    &tierOld, &tierNew);
                }
                else if (success)
                {
                    verdict = "held";
                    NotorietyUnchanged(
                        b.targetPlayer, b.id, Acore::StringFormat("You fell, but your group held ({})", groupStr),
                        Acore::StringFormat("prey killed, but only {}; band lost {}", groupStr, bandStr));
                }
                else
                {
                    Player* t = ObjectAccessor::FindPlayer(b.targetPlayer);
                    if (t && t->IsInWorld() && t->IsAlive() && !t->HasPlayerFlag(PLAYER_FLAGS_GHOST))
                    {
                        if (tally.groupN && PctAtLeast(tally.groupDead, tally.groupN, cfg.surviveGroupDeadPct) &&
                            !bandBroken)
                        {
                            // owner 2026-11-17: a prey who escapes alive (a rogue can always vanish) while
                            // the band kills most of his fighting group was still defeated -> tier loss
                            verdict = "fell";
                            g_deathTierTaken[preyRaw] = g_now;
                            NotorietyKilled(
                                b.targetPlayer, b.id,
                                Acore::StringFormat("You escaped, but your group fell to the war-band ({}; the band "
                                                    "lost only {}).",
                                                    groupStr, bandStr),
                                Acore::StringFormat("{}: prey alive, but {}; band lost only {}", reason, groupStr,
                                                    bandStr),
                                &tierOld, &tierNew);
                        }
                        else
                        {
                            verdict = "survived";
                            std::string const detail =
                                tally.groupN ? Acore::StringFormat("band: {} dead; your group: {}", bandStr, groupStr)
                                             : Acore::StringFormat("band: {} dead", bandStr);
                            NotorietySurvived(t, b.id, reason, detail, &tierOld, &tierNew);
                        }
                    }
                }
            }
            // "loss" = the band killed the prey, "win" = the prey is alive after an engaged fight
            Player* prey = ObjectAccessor::FindPlayer(b.targetPlayer);
            if (wantEvent && prey && prey->IsInWorld() &&
                (success || (prey->IsAlive() && !prey->HasPlayerFlag(PLAYER_FLAGS_GHOST))))
            {
                // dead = the prey (when killed) + his companions that fought the band and died (the tally's list);
                // wiped = killed together with every fighting companion (a grouped prey only, as before)
                std::vector<std::string> dead;
                if (success || !prey->IsAlive())
                    dead.push_back(prey->GetName());
                dead.insert(dead.end(), tally.deadNames.begin(), tally.deadNames.end());
                bool const wiped = success && tally.groupN && tally.groupDead == tally.groupN;
                WriteBandEvent(BandEventHead(success ? "loss" : "win", b, prey, evSum) +
                               Acore::StringFormat(",\"reason\":\"{}\",\"focus\":\"{}\",\"focusList\":\"{}\",\"dead\":\"{}\","
                                                   "\"wiped\":{},\"tierOld\":{},\"tierNew\":{},\"levelBonus\":{},"
                                                   "\"verdict\":\"{}\",\"groupDead\":{},\"groupN\":{},\"bandDead\":{},"
                                                   "\"bandN\":{}}}",
                                                   JsonEsc(reason), JsonEsc(evFocus), JsonEsc(evFocusList),
                                                   JsonEsc(JoinNames(dead)), wiped ? "true" : "false", tierOld, tierNew,
                                                   tierNew >= 0 ? TierLevelBonus(uint32(tierNew)) : 0u, verdict,
                                                   tally.groupDead, tally.groupN, tally.bandDead, tally.bandN));
            }
        }
        b.engageEventSent = false;
        b.firstFocusName.clear();
        b.focusNames.clear();
        if (success)
            ++g_killsTotal;
        // A decided player hunt (the band engaged and won, retreated, wiped or ran out of time): the band is done
        // (dissolved by FastTick) and its members leave that player alone for TargetCooldownMin.
        if (!b.targetPlayer.IsEmpty() && (b.engaged || success))
        {
            AddVeto(b.members, b.targetPlayer, uint64(cfg.targetCooldownMin) * MINUTE * IN_MILLISECONDS);
            b.finish = (success ? "won: " : "defeated: ") + reason;
            if (!cfg.notoEnable && judge)  // else the notoriety message says it (no message on GM / shutdown ends)
                if (Player* t = ObjectAccessor::FindPlayer(b.targetPlayer); t && IsRealPlayer(t))
                    ChatHandler(t->GetSession())
                        .SendSysMessage(success ? "|cffffd700You fell to the war-band.|r"
                                                : "|cffffd700War-band defeated!|r");
        }
        uint32 otherBand = b.targetBand;
        b.state = b.engaged || success ? BandState::Resting : BandState::Roaming;
        b.restUntilMs = g_now + uint64(cfg.bandRestMin) * MINUTE * IN_MILLISECONDS;
        b.nextEvalMs = g_now + uint64(cfg.huntEvalSec) * IN_MILLISECONDS;
        b.targetPlayer = ObjectGuid::Empty;
        b.targetBand = 0;
        b.forced = false;
        b.engaged = false;
        b.regroupStartMs = 0;
        b.regrouped = false;
        b.hubSinceMs = 0;
        b.hubHeld = false;
        b.preyStruckMs = 0;
        b.preyDeadAtMs = 0;
        b.preyParts.clear();
        if (Player* leader = ObjectAccessor::FindPlayer(b.leader))
            if (PlayerbotAI* ai = GET_PLAYERBOT_AI(leader))
            {
                ai->rpgInfo.ChangeToIdle();
                if (!ai->HasStrategy("grind", BOT_STATE_NON_COMBAT))
                    ai->ChangeStrategy("+grind", BOT_STATE_NON_COMBAT);
            }
        LOG_INFO("module", "[Warband] #{} {} hunt over: {}", b.id, TeamName(b.team), reason);
        // Hunter band: whatever ended the hunt (outcome or not), FastTick decides next - roam elsewhere or dissolve.
        // (The "called off" path of HuntTick clears this again: that band refills and goes on.)
        if (!b.forPlayer.IsEmpty())
        {
            b.afterHunt = true;
            b.afterWhy = reason;
        }
        if (Band* o = FindBand(otherBand))
            if (o->targetBand == b.id)
                EndHunt(*o, success ? "lost the band fight" : reason, false);
    }

    void EvaluateHunt(Band& b, Player* leader)
    {
        if (g_now < b.nextEvalMs)
            return;
        b.nextEvalMs = g_now + uint64(cfg.huntEvalSec * IN_MILLISECONDS * frand(0.5f, 1.5f));
        // Grinding leaders are in combat with mobs most of the time; only a fight with a player blocks the decision
        // (live 2026-11-07: with IsInCombat() here bands formed but never hunted the player).
        Unit* lv = leader->GetVictim();
        if (!leader->IsAlive() || (lv && lv->IsPlayer()) || !LocationAllowed(leader))
            return;
        // Strength gate (MinHuntSize): an under-strength band keeps recruiting (MaintainBand) instead of hunting
        // (live 2026-11-08: a 3-bot band formed right after a restart and attacked the player at 3/5).
        uint32 alive = 0;
        for (ObjectGuid const& g : b.members)
            if (Player* p = ObjectAccessor::FindPlayer(g))
                alive += p->IsAlive() ? 1 : 0;
        if (alive < cfg.minHuntSize)
        {
            Dbg(Acore::StringFormat("#{} holds the hunt: {} alive of {} members, needs {}", b.id, alive,
                                    uint32(b.members.size()), cfg.minHuntSize));
            return;
        }
        float avg = BandAvgLevel(b);

        // Hunter band: only its own prey, as soon as he is huntable and out of a safe hub (no chance roll, no range
        // or level gate: it was formed for him, near him).
        if (!b.forPlayer.IsEmpty())
        {
            if (b.postHunt)
                return;
            b.nextEvalMs = g_now + 2 * IN_MILLISECONDS;
            Player* t = ObjectAccessor::FindPlayer(b.forPlayer);
            if (!t || t->GetMapId() != leader->GetMapId() || !PlayerHuntable(t) || InSafeHub(t) ||
                PlayerTargetedByBand(b.forPlayer, b.id))
                return;
            CommitPlayer(b, leader, t, false);
            return;
        }

        // (a) enemy real player
        Player* best = nullptr;
        float bestDist = cfg.huntRadius;
        for (RealPlayerInfo const& rp : g_realPlayers)
        {
            if (rp.team == b.team || rp.mapId != leader->GetMapId())
                continue;
            // A notorious player may be hunted by a band up to the tier bonus below him (it is raised on commit),
            // and by one up to the bonus above him.
            uint32 bonus = TierLevelBonus(GetTier(rp.guid));
            float gapAbove = float(cfg.maxLevelGap + bonus);
            float gapBelow = float(std::max(cfg.maxLevelGapBelow, bonus));
            if (float(rp.level) > avg + gapAbove || float(rp.level) + gapBelow < avg)
                continue;
            uint64 raw = rp.guid.GetRawValue();
            auto cd = g_playerCooldown.find(raw);
            if (cd != g_playerCooldown.end() && cd->second > g_now)
                continue;
            auto died = g_playerDiedToBand.find(raw);
            if (died != g_playerDiedToBand.end() && g_now - died->second < RECENT_DEATH_MS)
                continue;
            if (PlayerTargetedByBand(rp.guid, b.id))
                continue;
            Player* t = ObjectAccessor::FindPlayer(rp.guid);
            if (!PlayerHuntable(t))
                continue;
            if (InSafeHub(t))  // never start a hunt on a player in a town / rest area
            {
                Dbg(Acore::StringFormat("#{} skips {}: in a safe hub", b.id, t->GetName()));
                continue;
            }
            float d = leader->GetExactDist(t);
            if (d <= bestDist)
            {
                best = t;
                bestDist = d;
            }
        }
        if (best)
        {
            if (urand(1, 100) <= cfg.huntChancePct)
                CommitPlayer(b, leader, best, false);
            else
                Dbg(Acore::StringFormat("#{} sees {} at {:.0f} yd, lets him pass this time", b.id, best->GetName(), bestDist));
            return;
        }

        // (b) enemy band (BandVsBandPct, default 0: fights no player ever sees)
        if (!cfg.bandVsBandPct || urand(1, 100) > cfg.bandVsBandPct)
            return;
        Band* bestBand = nullptr;
        bestDist = cfg.huntRadius;
        for (auto& [id, o] : g_bands)
        {
            if (o.team == b.team || o.mapId != b.mapId || o.state == BandState::Hunting ||
                o.state == BandState::Gathering)
                continue;
            if (std::fabs(BandAvgLevel(o) - avg) > float(cfg.maxLevelGap))
                continue;
            Player* ol = ObjectAccessor::FindPlayer(o.leader);
            if (!ol || !ol->IsInWorld() || ol->GetMapId() != leader->GetMapId() || !LocationAllowed(ol))
                continue;
            float d = leader->GetExactDist(ol);
            if (d <= bestDist)
            {
                bestBand = &o;
                bestDist = d;
            }
        }
        if (bestBand && urand(1, 100) <= cfg.huntChancePct)
            CommitBand(b, leader, *bestBand);
    }

    void AttackWith(Player* p, Unit* victim)
    {
        PlayerbotAI* ai = GET_PLAYERBOT_AI(p);
        if (!ai || !p->IsAlive() || p->GetVictim() == victim)
            return;
        if (!p->IsValidAttackTarget(victim))
            return;
        p->SetSelection(victim->GetGUID());
        ai->GetAiObjectContext()->GetValue<Unit*>("current target")->Set(victim);
        ai->ChangeEngine(BOT_STATE_COMBAT);
        // Stealthed (opener): no auto attack, the class AI opens from stealth (Cheap Shot / Ambush / Pounce).
        if (p->HasStealthAura())
            return;
        p->Attack(victim, p->IsWithinMeleeRange(victim) || !PlayerbotAI::IsRanged(p));
    }

    // ------------------------------------------------------------------------------------------------ team play
    // Engaged bands (BotTactics.Warband.Team.*), world thread, every FAST_TICK_MS: prey group, team focus with
    // hysteresis, prey-healer control (CC chain via bt pvp), peel for the band healer, opener, retreat. The plan
    // is published to the members' map threads through BtTeam (guids only).
    uint64 GameMs() { return uint64(GameTime::GetGameTimeMS().count()); }

    bool HasClassList(std::array<std::vector<std::string>, BtPvp::CLASS_SLOTS> const& lists, Player* p)
    {
        uint8 cls = p->getClass();
        return cls < lists.size() && !lists[cls].empty();
    }

    // Enemy players the band fights: its targets (prey player / enemy band), the prey player's group members
    // within PreyRadius of him, and any enemy player (or the owner of an enemy pet) hitting a member.
    std::vector<Player*> CollectPrey(Band& b, Player* tp, std::vector<Player*> const& enemies,
                                     std::vector<Player*> const& own)
    {
        std::vector<Player*> prey;
        uint32 mapId = own.front()->GetMapId();
        auto add = [&](Player* e)
        {
            if (e && e->IsInWorld() && e->IsAlive() && e->GetMapId() == mapId && !e->IsGameMaster() &&
                e->GetTeamId() != b.team && std::find(prey.begin(), prey.end(), e) == prey.end())
                prey.push_back(e);
        };
        for (Player* e : enemies)
            add(e);
        if (!b.targetPlayer.IsEmpty() && tp)
            if (Group* g = tp->GetGroup())
                for (GroupReference* ref = g->GetFirstMember(); ref; ref = ref->next())
                    if (Player* m = ref->GetSource())
                        if (m != tp && m->IsInWorld() && m->GetMapId() == tp->GetMapId() &&
                            m->GetExactDist(tp) <= cfg.team.preyRadius)
                            add(m);
        for (Player* p : own)
            for (Unit* a : p->getAttackers())
                if (a)
                    add(a->GetCharmerOrOwnerPlayerOrPlayerItself());
        return prey;
    }

    float MinDistTo(std::vector<Player*> const& own, Unit* u)
    {
        float best = 1e9f;
        for (Player* p : own)
            best = std::min(best, p->GetExactDist(u));
        return best;
    }

    // A healer without another prey member within 30 yd: alone, nobody to peel for him.
    bool Exposed(Player* h, std::vector<Player*> const& prey)
    {
        for (Player* e : prey)
            if (e != h && e->GetExactDist(h) <= 30.0f)
                return false;
        return true;
    }

    // Lower is better. Squishy and low first (cloth +0 .. plate +36), a little distance, execute range far ahead.
    // Not eligible: turtled (Divine Shield, Ice Block, Hand of Protection, Deterrence, Cloak of Shadows,
    // Dispersion), or the healer while he is neither low, exposed, nor the only prey.
    float FocusScore(Player* e, Player* ref, std::vector<Player*> const& prey, bool& eligible)
    {
        float hp = e->GetHealthPct();
        eligible = !ArenaKillTargetValue::HasTurtleAura(e);
        if (eligible && prey.size() > 1 && ArenaKillTargetValue::IsHealerSpec(e))
            eligible = hp <= cfg.team.healerFocusPct || hp <= cfg.team.executePct || Exposed(e, prey);
        float s = hp + float(ArenaKillTargetValue::SquishRank(e->getClass())) * 12.0f + ref->GetExactDist(e) * 0.3f;
        if (hp <= cfg.team.executePct)
            s -= 1000.0f;
        return s;
    }

    std::string NameOf(ObjectGuid g)
    {
        if (g.IsEmpty())
            return "-";
        if (Player* p = ObjectAccessor::FindPlayer(g))
            return p->GetName();
        return g.ToString();
    }

    // ---- kill order healer_first: a situational score over the prey group (lower = kill first) -----------------
    // Big defensives, sampled on the prey every team tick (world thread). While one is up the enemy is a worse
    // target (Ice Block / Divine Shield / Deterrence: not a target at all); once used, a much better one until its
    // cooldown is back (nominal WotLK cooldown; Hand of Protection / Pain Suppression: Forbearance / the priest's
    // cooldown, close enough).
    struct Defensive
    {
        std::array<uint32, 3> ids;
        uint32 cdSec;
        char const* name;
        bool escape;  // also one of his ways out (lowers the escape rank once spent)
    };
    constexpr Defensive DEFENSIVES[] = {
        {{45438, 0, 0}, 240, "Ice Block", true},
        {{642, 0, 0}, 300, "Divine Shield", true},
        {{1022, 5599, 10278}, 120, "Hand of Protection", false},
        {{19263, 0, 0}, 90, "Deterrence", true},
        {{5277, 26669, 0}, 180, "Evasion", true},
        {{31224, 0, 0}, 90, "Cloak of Shadows", true},
        {{22812, 0, 0}, 60, "Barkskin", false},
        {{33206, 0, 0}, 180, "Pain Suppression", false},
        {{871, 0, 0}, 300, "Shield Wall", false},
        {{48792, 0, 0}, 120, "Icebound Fortitude", false},
        {{48707, 0, 0}, 45, "Anti-Magic Shell", false},
        {{47585, 0, 0}, 120, "Dispersion", true},
    };
    constexpr std::size_t DEF_COUNT = sizeof(DEFENSIVES) / sizeof(DEFENSIVES[0]);
    constexpr uint32 SPELL_CYCLONE_AURA = 33786;

    struct DefSeen
    {
        uint64 lastActiveMs = 0;
        bool active = false;
    };
    std::unordered_map<uint64, std::array<DefSeen, DEF_COUNT>> g_defSeen;  // world thread only
    uint64 g_defPruneMs = 0;

    bool HasDefensive(Player* e, Defensive const& d)
    {
        for (uint32 id : d.ids)
            if (id && e->HasAura(id))
                return true;
        return false;
    }

    void ObserveDefensives(Band const& b, std::vector<Player*> const& prey)
    {
        for (Player* e : prey)
        {
            auto& seen = g_defSeen[e->GetGUID().GetRawValue()];
            for (std::size_t i = 0; i < DEF_COUNT; ++i)
            {
                bool on = HasDefensive(e, DEFENSIVES[i]);
                if (on)
                {
                    if (!seen[i].active)
                        Dbg(Acore::StringFormat("#{} {} uses {}", b.id, e->GetName(), DEFENSIVES[i].name));
                    seen[i].lastActiveMs = g_now;
                }
                seen[i].active = on;
            }
        }
        if (g_now - g_defPruneMs < uint64(MINUTE) * IN_MILLISECONDS)
            return;
        g_defPruneMs = g_now;
        for (auto it = g_defSeen.begin(); it != g_defSeen.end();)
        {
            bool keep = false;
            for (DefSeen const& s : it->second)
                keep |= s.lastActiveMs && g_now - s.lastActiveMs < 600 * IN_MILLISECONDS;
            it = keep ? std::next(it) : g_defSeen.erase(it);
        }
    }

    // Defensives used and still on cooldown (not up right now); 'escapes' counts the escape-type ones; 'up' names
    // a defensive running now (or null), 'lastSpent' one of the spent ones.
    uint32 SpentDefensives(Player* e, uint32& escapes, char const*& up, char const*& lastSpent)
    {
        escapes = 0;
        up = nullptr;
        lastSpent = nullptr;
        auto it = g_defSeen.find(e->GetGUID().GetRawValue());
        if (it == g_defSeen.end())
            return 0;
        uint32 n = 0;
        for (std::size_t i = 0; i < DEF_COUNT; ++i)
        {
            DefSeen const& s = it->second[i];
            if (s.active)
            {
                up = DEFENSIVES[i].name;
                continue;
            }
            if (s.lastActiveMs && g_now - s.lastActiveMs < uint64(DEFENSIVES[i].cdSec) * IN_MILLISECONDS)
            {
                ++n;
                escapes += DEFENSIVES[i].escape ? 1 : 0;
                lastSpent = DEFENSIVES[i].name;
            }
        }
        return n;
    }

    // Ways out per class (owner: a shaman is often the easiest kill, a mage blinks / blocks / slows everyone).
    uint32 EscapeRank(Player* e)
    {
        switch (e->getClass())
        {
            case CLASS_SHAMAN: return 0;
            case CLASS_WARLOCK:
            case CLASS_PRIEST:
            case CLASS_WARRIOR:
            case CLASS_DEATH_KNIGHT: return 1;
            case CLASS_PALADIN:
            case CLASS_DRUID:
            case CLASS_HUNTER: return 2;
            default: return 3;  // mage, rogue
        }
    }

    // Takes no damage from the whole band right now (Divine Shield, Ice Block, Cyclone, Deterrence), or null.
    char const* BandImmune(Player* e)
    {
        if (e->HasAura(642))
            return "Divine Shield";
        if (e->HasAura(45438))
            return "Ice Block";
        if (e->HasAura(SPELL_CYCLONE_AURA))
            return "Cyclone";
        if (e->HasAura(19263))
            return "Deterrence";
        return nullptr;
    }

    // This member's main damage does nothing to 'e' (adds Hand of Protection vs melee / hunters, Cloak / AMS vs casters).
    bool ImmuneFor(Player* p, Player* e)
    {
        return BandImmune(e) || ai::pvp::IsImmuneToBotDamage(e, PlayerbotAI::IsCaster(p));
    }

    // Our side holds 'e' in a CC that damage would break (ai::pvp::HasTeamBreakableControl): its name, else null.
    char const* OurBreakableCc(Player* leader, Player* e)
    {
        if (!ai::pvp::HasTeamBreakableControl(leader, e))
            return nullptr;
        for (auto const& [spellId, app] : e->GetAppliedAuras())
        {
            Aura const* a = app->GetBase();
            SpellInfo const* info = a->GetSpellInfo();
            if (app->IsPositive() || a->IsPassive())
                continue;
            bool fear = info->HasAura(SPELL_AURA_MOD_FEAR);
            if (fear || ((info->AuraInterruptFlags & AURA_INTERRUPT_FLAG_TAKE_DAMAGE) && ai::pvp::IsLossOfControlSpell(info)))
                return info->SpellName[0] && *info->SpellName[0] ? info->SpellName[0] : "CC";
        }
        return "CC";
    }

    bool IsPreyHealer(Player* e)
    {
        return ArenaKillTargetValue::IsHealerSpec(e) ||
               BtTeam::RecentHeals(e->GetGUID().GetRawValue()) >= cfg.team.healerObservedHeals;
    }

    // A member within ReachYards with line of sight.
    bool Reachable(std::vector<Player*> const& own, Player* e)
    {
        for (Player* p : own)
            if (p->GetExactDist(e) <= cfg.team.reachYards && p->IsWithinLOSInMap(e))
                return true;
        return false;
    }

    uint64 ReachableAt(Band const& b, Player* e)
    {
        auto it = b.reachableAtMs.find(e->GetGUID().GetRawValue());
        return it == b.reachableAtMs.end() ? 0 : it->second;
    }

    // Why 'e' cannot be the focus now (empty = valid). The current focus keeps FocusLostMs of grace when it is out
    // of reach / LoS; any other candidate must be reachable this tick. 'temporary': immunity or our own CC (the band
    // comes back to him as soon as it ends).
    std::string FocusInvalid(Band const& b, Player* leader, Player* e, std::vector<Player*> const& prey, bool current,
                             bool& temporary)
    {
        temporary = false;
        if (!e->IsAlive())
            return "died";
        if (std::find(prey.begin(), prey.end(), e) == prey.end())
            return "left the fight";
        if (char const* imm = BandImmune(e))
        {
            temporary = true;
            return Acore::StringFormat("in {}", imm);
        }
        if (char const* cc = OurBreakableCc(leader, e))
        {
            temporary = true;
            return Acore::StringFormat("{} by us", cc);
        }
        uint64 at = ReachableAt(b, e);
        if (current ? (!at || g_now - at > cfg.team.focusLostMs) : at != g_now)
            return current ? Acore::StringFormat("out of reach / LoS > {:.0f} s", cfg.team.focusLostMs / 1000.0f)
                           : std::string("out of reach");
        return {};
    }

    // Lower = kill first: HP%, execute bonus, healer bonus (only reaches valid, reachable healers: FocusInvalid runs
    // first), defensives up (+) or spent (-), escapes, armor / tank role, a little convergence and distance.
    float KillScore(Player* e, std::vector<Player*> const& own, std::string& tags)
    {
        float hp = e->GetHealthPct();
        float s = hp;
        tags.clear();
        auto tag = [&](std::string const& t) { tags += (tags.empty() ? "" : ", ") + t; };
        if (hp <= cfg.team.executePct)
        {
            s -= cfg.team.executeBonus;
            tag(Acore::StringFormat("execute {:.0f}%", hp));
        }
        if (IsPreyHealer(e))
        {
            s -= cfg.team.healerBonus;
            tag(ArenaKillTargetValue::IsHealerSpec(e) ? "healer" : "healer (observed heals)");
        }
        uint32 escSpent = 0;
        char const* up = nullptr;
        char const* spentName = nullptr;
        uint32 spent = SpentDefensives(e, escSpent, up, spentName);
        if (up)
        {
            s += 35.0f;
            tag(Acore::StringFormat("{} up", up));
        }
        if (spent)
        {
            s -= std::min(40.0f, 20.0f * float(spent));
            tag(Acore::StringFormat("{} used", spentName));
        }
        uint32 esc = EscapeRank(e);
        esc = esc > escSpent ? esc - escSpent : 0;
        s += 8.0f * float(esc);
        s += 6.0f * float(ArenaKillTargetValue::SquishRank(e->getClass()));
        if (PlayerbotAI::IsTank(e, true))
            s += 15.0f;
        uint32 on = 0;
        for (Player* p : own)
            on += p->GetVictim() == e ? 1 : 0;
        s -= std::min(20.0f, 5.0f * float(on));
        s += 0.3f * MinDistTo(own, e);
        return s;
    }

    // healer_first focus pick with stickiness; logs every change with its reason.
    void PickFocusHealerFirst(Band& b, Player* leader, std::vector<Player*> const& prey, std::vector<Player*> const& own)
    {
        Player* cur = b.focus.IsEmpty() ? nullptr : ObjectAccessor::FindPlayer(b.focus);
        if (cur && (!cur->IsInWorld() || cur->GetMapId() != leader->GetMapId()))
            cur = nullptr;
        bool curTemp = false;
        std::string curWhy;
        if (!b.focus.IsEmpty())
            curWhy = cur ? FocusInvalid(b, leader, cur, prey, true, curTemp) : std::string("is gone");
        bool curValid = cur && curWhy.empty();

        Player* best = nullptr;
        float bestS = 1e9f, curS = 1e9f;
        std::string bestTags;
        for (Player* e : prey)
        {
            bool tmp = false;
            if (e == cur ? !curValid : !FocusInvalid(b, leader, e, prey, false, tmp).empty())
                continue;
            std::string tags;
            float s = KillScore(e, own, tags);
            if (e == cur)
                curS = s;
            if (s < bestS)
            {
                bestS = s;
                best = e;
                bestTags = tags;
            }
        }

        // Back on a focus dropped for a temporary reason (immunity / our CC) as soon as it is valid again.
        Player* back = nullptr;
        if (!b.returnTo.IsEmpty() && b.returnTo != b.focus)
        {
            if (g_now >= b.returnUntilMs)
                b.returnTo = ObjectGuid::Empty;
            else if (Player* r = ObjectAccessor::FindPlayer(b.returnTo))
            {
                bool tmp = false;
                if (r->IsInWorld() && r->GetMapId() == leader->GetMapId() &&
                    FocusInvalid(b, leader, r, prey, false, tmp).empty())
                    back = r;
            }
        }

        Player* pick = nullptr;
        std::string why, tags;
        if (back)
        {
            pick = back;
            why = Acore::StringFormat("back on {}: immunity / our CC is over", back->GetName());
            KillScore(back, own, tags);
            b.returnTo = ObjectGuid::Empty;
        }
        else if (curValid && (best == cur || bestS > curS - cfg.team.switchMargin))
            pick = cur;
        else if (curValid)
        {
            pick = best;
            tags = bestTags;
            why = Acore::StringFormat("{} scores {:.0f} better than {}", best->GetName(), curS - bestS, cur->GetName());
        }
        else
        {
            pick = best;
            tags = bestTags;
            why = cur ? Acore::StringFormat("{} {}", cur->GetName(), curWhy)
                      : (b.focus.IsEmpty() ? std::string("first pick") : "focus " + curWhy);
            if (cur && curTemp)
            {
                b.returnTo = b.focus;
                b.returnUntilMs = g_now + 20 * IN_MILLISECONDS;
            }
        }

        ObjectGuid newFocus = pick ? pick->GetGUID() : ObjectGuid::Empty;
        if (newFocus == b.focus)
            return;
        LOG_INFO("module", "[Warband] #{} focus {} -> {} ({}){}", b.id, cur ? cur->GetName() : NameOf(b.focus),
                 pick ? pick->GetName() : "-", why,
                 pick ? Acore::StringFormat(" [{:.0f}%{}{}]", pick->GetHealthPct(), tags.empty() ? "" : ", ", tags)
                      : std::string(" - nobody qualifies, members fight their attackers"));
        b.focus = newFocus;
        if (pick)
        {
            if (b.firstFocusName.empty())
                b.firstFocusName = pick->GetName();
            if (b.focusNames.empty() || b.focusNames.back() != pick->GetName())
                if (b.focusNames.size() < 6)
                    b.focusNames.push_back(pick->GetName());
        }
    }

    // Members allowed to CC 'target' (stable: the previous controllers get a 15 yd head start), healers excluded.
    void AssignCcBots(Band& b, std::vector<Player*> const& own, Player* target, uint32 count,
                      BtPvp::SpellLists const& lists)
    {
        std::vector<ObjectGuid> oldCc = b.ccBots;
        b.ccBots.clear();
        if (!target || !count)
            return;
        std::vector<std::pair<float, Player*>> cands;
        for (Player* p : own)
        {
            if (IsHealer(p) || !HasClassList(lists.chainCc, p))
                continue;
            float d = p->GetExactDist(target);
            if (std::find(oldCc.begin(), oldCc.end(), p->GetGUID()) != oldCc.end())
                d -= 15.0f;
            cands.emplace_back(d, p);
        }
        std::sort(cands.begin(), cands.end(), [](auto const& x, auto const& y) { return x.first < y.first; });
        for (size_t i = 0; i < cands.size() && i < count; ++i)
            b.ccBots.push_back(cands[i].second->GetGUID());
    }

    // healer_first off target: the prey healer while he is not the focus (keep him locked), else the enemy most
    // dangerous to the band: recent damage on members (double on the band healer), else whoever targets a member.
    Player* PickOffTarget(Band const& b, std::vector<Player*> const& prey, std::vector<Player*> const& own, Player* focus)
    {
        Player* healer = nullptr;
        float hd = 1e9f;
        for (Player* e : prey)
        {
            if (e == focus || !IsPreyHealer(e) || BandImmune(e))
                continue;
            float d = MinDistTo(own, e);
            if (d < hd)
            {
                hd = d;
                healer = e;
            }
        }
        if (healer)
            return healer;
        Player* best = nullptr;
        float bestT = 0.0f;
        for (Player* e : prey)
        {
            if (e == focus || BandImmune(e))
                continue;
            float t = BtTeam::RecentDamage(b.id, e->GetGUID().GetRawValue());
            bool targeting = false, onHealer = false;
            for (Player* p : own)
                if (e->GetVictim() == p || e->GetTarget() == p->GetGUID())
                {
                    targeting = true;
                    onHealer |= IsHealer(p);
                }
            t = t * (onHealer ? 2.0f : 1.0f) + (targeting ? 1.0f : 0.0f);
            if (t > bestT)
            {
                bestT = t;
                best = e;
            }
        }
        return best;
    }

    void EvaluateTeam(Band& b, Player* leader, std::vector<Player*> const& prey, std::vector<Player*> const& own,
                      Player* cur)
    {
        float reach = 2.0f * cfg.engageYards;
        std::shared_ptr<BtPvp::SpellLists const> lists = BtPvp::GetSpellLists();
        Player* pick = nullptr;

        if (cfg.team.healerFirst)
        {
            // 1. Focus: situational kill order with stickiness (PickFocusHealerFirst logs every change).
            PickFocusHealerFirst(b, leader, prey, own);
            pick = b.focus.IsEmpty() ? nullptr : ObjectAccessor::FindPlayer(b.focus);
        }
        else
        {
            // 1. Focus, legacy (hysteresis: keep the current one unless the best is SwitchMargin better; execute wins).
            Player* best = nullptr;
            float bestS = 1e9f, curS = 1e9f;
            bool curOk = false;
            for (Player* e : prey)
            {
                if (MinDistTo(own, e) > reach)
                    continue;
                bool eligible = false;
                float s = FocusScore(e, leader, prey, eligible);
                if (!eligible)
                    continue;
                if (e == cur)
                {
                    curS = s;
                    curOk = true;
                }
                if (s < bestS)
                {
                    bestS = s;
                    best = e;
                }
            }
            pick = (curOk && best != cur && bestS > curS - cfg.team.switchMargin) ? cur : best;
            ObjectGuid newFocus = pick ? pick->GetGUID() : ObjectGuid::Empty;
            if (newFocus != b.focus)
                Dbg(Acore::StringFormat("#{} focus -> {} ({:.0f}%{}{}) [was {}]", b.id, pick ? pick->GetName() : "-",
                                        pick ? pick->GetHealthPct() : 0.0f,
                                        pick && ArenaKillTargetValue::IsHealerSpec(pick) ? ", healer" : "",
                                        pick && pick->GetHealthPct() <= cfg.team.executePct ? ", execute" : "",
                                        NameOf(b.focus)));
            b.focus = newFocus;
        }

        // 2. Off target to control (never the focus) and the members allowed to CC it (stable selection).
        //    legacy: the prey healer (Team.HealerCc / HealerCcBots); healer_first: the prey healer while he is not
        //    the focus, else the enemy most dangerous to the band (Team.OffTargetCc / OffTargetCcBots).
        Player* off = nullptr;
        uint32 ccCount = 0;
        if (cfg.team.healerFirst)
        {
            if (cfg.team.offTargetCc)
            {
                off = PickOffTarget(b, prey, own, pick);
                ccCount = cfg.team.offTargetCcBots;
            }
        }
        else
        {
            float hd = 1e9f;
            for (Player* e : prey)
                if (e != pick && ArenaKillTargetValue::IsHealerSpec(e) && leader->GetExactDist(e) < hd)
                {
                    hd = leader->GetExactDist(e);
                    off = e;
                }
            ccCount = cfg.team.healerCc ? cfg.team.healerCcBots : 0;
        }
        ObjectGuid oldTarget = b.ccTarget;
        std::vector<ObjectGuid> oldCc = b.ccBots;
        b.ccTarget = off ? off->GetGUID() : ObjectGuid::Empty;
        if (lists)
            AssignCcBots(b, own, ccCount ? off : nullptr, ccCount, *lists);
        else
            b.ccBots.clear();
        if ((b.ccBots != oldCc || b.ccTarget != oldTarget) && !b.ccBots.empty())
        {
            std::string names;
            for (ObjectGuid const& g : b.ccBots)
                names += (names.empty() ? "" : ", ") + NameOf(g);
            Dbg(Acore::StringFormat("#{} off target {} ({:.0f}%{}), controlled by {}", b.id, off->GetName(),
                                    off->GetHealthPct(), IsPreyHealer(off) ? ", healer" : "", names));
        }

        // 3. Peel: a prey member hitting (or casting a harmful spell at) a band healer.
        ObjectGuid oldPeeler = b.peeler, oldPeelTarget = b.peelTarget;
        b.peeler = ObjectGuid::Empty;
        b.peelTarget = ObjectGuid::Empty;
        if (cfg.team.peel && lists && own.size() >= 3)  // 3+ members: one may peel for the band healer
        {
            Player* attacker = nullptr;
            Player* ownHealer = nullptr;
            float ad = 1e9f;
            for (Player* h : own)
            {
                if (!IsHealer(h))
                    continue;
                for (Player* e : prey)
                {
                    bool onHealer = e->GetVictim() == h;
                    for (CurrentSpellTypes type : {CURRENT_GENERIC_SPELL, CURRENT_CHANNELED_SPELL})
                    {
                        Spell* sp = onHealer ? nullptr : e->GetCurrentSpell(type);
                        if (sp && sp->m_targets.GetUnitTargetGUID() == h->GetGUID() && !sp->GetSpellInfo()->IsPositive())
                            onHealer = true;
                    }
                    if (onHealer && e->GetExactDist(h) < ad)
                    {
                        ad = e->GetExactDist(h);
                        attacker = e;
                        ownHealer = h;
                    }
                }
            }
            if (attacker)
            {
                Player* peeler = nullptr;
                float pd = 1e9f;
                for (Player* p : own)
                {
                    if (IsHealer(p) || !HasClassList(lists->peel, p))
                        continue;
                    float d = p->GetExactDist(attacker);
                    if (std::find(b.ccBots.begin(), b.ccBots.end(), p->GetGUID()) != b.ccBots.end())
                        d += 10.0f;  // the healer controllers have their own job
                    if (p->GetGUID() == oldPeeler)
                        d -= 10.0f;
                    if (d < pd)
                    {
                        pd = d;
                        peeler = p;
                    }
                }
                if (peeler)
                {
                    b.peeler = peeler->GetGUID();
                    b.peelTarget = attacker->GetGUID();
                    if (b.peeler != oldPeeler || b.peelTarget != oldPeelTarget)
                        Dbg(Acore::StringFormat("#{} {} is on our healer {} ({:.0f}%): {} peels", b.id,
                                                attacker->GetName(), ownHealer->GetName(), ownHealer->GetHealthPct(),
                                                peeler->GetName()));
                }
            }
        }
    }

    void PublishTeam(Band const& b, std::vector<Player*> const& prey)
    {
        BtTeam::Info info;
        info.bandId = b.id;
        info.focus = b.focus.GetRawValue();
        info.ccTarget = b.ccBots.empty() ? 0 : b.ccTarget.GetRawValue();
        info.peelTarget = b.peelTarget.GetRawValue();
        info.peeler = b.peeler.GetRawValue();
        info.openerUntilMs = b.openerUntilGameMs;
        info.burstUntilMs = b.burstUntilGameMs;
        info.healerCcPct = cfg.team.healerCcPct;
        info.ccAnyHp = cfg.team.healerFirst;
        info.chain = cfg.team.ccChain;
        if (cfg.team.healerFirst && !b.focus.IsEmpty())
            for (Player* e : prey)
                if (e->GetGUID() == b.focus)
                    info.stunFocusAnyHp = IsPreyHealer(e);
        for (ObjectGuid const& g : b.ccBots)
            info.ccBots.push_back(g.GetRawValue());
        for (ObjectGuid const& g : b.members)
            info.members.push_back(g.GetRawValue());
        for (Player* e : prey)
            info.prey.push_back(e->GetGUID().GetRawValue());
        BtTeam::Publish(std::move(info));
    }

    // Stealth classes go in stealthed (rogue: Stealth, cat druid: Prowl) and open with their stun.
    void Opener(Band& b, std::vector<Player*> const& own)
    {
        for (Player* p : own)
        {
            if (p->IsInCombat() || p->HasStealthAura() || IsHealer(p))
                continue;
            char const* spell = nullptr;
            if (p->getClass() == CLASS_ROGUE)
                spell = "stealth";
            else if (p->getClass() == CLASS_DRUID && p->GetShapeshiftForm() == FORM_CAT)
                spell = "prowl";
            PlayerbotAI* ai = spell ? GET_PLAYERBOT_AI(p) : nullptr;
            if (!ai || !ai->HasSpell(spell))
                continue;
            bool ok = ai->CastSpell(spell, p);
            Dbg(Acore::StringFormat("#{} opener: {} {} -> {}", b.id, p->GetName(), spell, ok ? "stealthed" : "failed"));
        }
    }

    // Disengage when the fight is lost: RetreatDead+ dead (or the healer dead with the band below RetreatBandPct)
    // while the focus is still healthy, or the band is low while the prey is not. Returns true when the band retreated (the hunt is over).
    bool TryRetreat(Band& b, Player* leader, std::vector<Player*> const& prey, std::vector<Player*> const& own,
                    Player* focus)
    {
        if (!cfg.team.retreat || g_now - b.engagedAtMs < cfg.team.retreatMinFightMs)
            return false;
        uint32 dead = 0;
        bool healerDead = false;
        for (ObjectGuid const& g : b.members)
            if (Player* p = ObjectAccessor::FindPlayer(g))
                if (!p->IsAlive())
                {
                    ++dead;
                    healerDead |= IsHealer(p);
                }
        float focusHp = focus ? focus->GetHealthPct() : 100.0f;
        float bandAvg = 0.0f, preyAvg = 0.0f;
        for (Player* p : own)
            bandAvg += p->GetHealthPct();
        bandAvg /= float(own.size());
        for (Player* e : prey)
            preyAvg += e->GetHealthPct();
        preyAvg = prey.empty() ? 0.0f : preyAvg / float(prey.size());

        // Losses: RetreatDead members dead, or the healer dead AND the rest of the band already below RetreatBandPct
        // average HP (live 2026-11-08: a band fled the moment its healer died, the other two at full HP). Either way
        // only while the focus is still above RetreatFocusPct (no fleeing from a kill that is about to land).
        bool const losses = dead >= cfg.team.retreatDead || (healerDead && bandAvg < cfg.team.retreatBandPct);
        std::string why;
        if (losses && focusHp > cfg.team.retreatFocusPct)
            why = Acore::StringFormat("{} dead{}, band at {:.0f}%, focus {} still at {:.0f}%", dead,
                                      healerDead ? " incl. the healer" : "", bandAvg, focus ? focus->GetName() : "-",
                                      focusHp);
        else if (!prey.empty() && bandAvg < cfg.team.retreatBandPct && preyAvg > cfg.team.retreatPreyPct)
            why = Acore::StringFormat("band at {:.0f}% average vs prey at {:.0f}%", bandAvg, preyAvg);
        if (why.empty())
            return false;

        // Away from the prey's centre.
        float cx = 0.0f, cy = 0.0f;
        for (Player* e : prey)
        {
            cx += e->GetPositionX();
            cy += e->GetPositionY();
        }
        float dx = 0.0f, dy = 0.0f, len = 0.0f;
        if (!prey.empty())
        {
            cx /= float(prey.size());
            cy /= float(prey.size());
            dx = leader->GetPositionX() - cx;
            dy = leader->GetPositionY() - cy;
            len = std::sqrt(dx * dx + dy * dy);
        }
        if (len < 1.0f)
        {
            float o = leader->GetOrientation() + 3.14159265f;
            dx = std::cos(o);
            dy = std::sin(o);
            len = 1.0f;
        }
        float x = leader->GetPositionX() + dx / len * cfg.team.retreatYards;
        float y = leader->GetPositionY() + dy / len * cfg.team.retreatYards;
        float z = leader->GetPositionZ();
        leader->UpdateGroundPositionZ(x, y, z);
        uint32 mapId = leader->GetMapId();

        LOG_INFO("module", "[Warband] #{} {} retreats ({}), {} member(s) alive; leader {} runs {:.0f} yd away",
                 b.id, TeamName(b.team), why, uint32(own.size()), leader->GetName(), cfg.team.retreatYards);
        // Defeat: the prey survived (tier up) and gets TargetCooldownMin before the next band (set by EndHunt; this
        // used to be overwritten with BandRestMin, which let the same band re-hunt him the moment its rest ended).
        EndHunt(b, "retreat: " + why, false);

        for (Player* p : own)
        {
            PlayerbotAI* ai = GET_PLAYERBOT_AI(p);
            if (!ai || !p->IsAlive())
                continue;
            p->AttackStop();
            p->SetSelection(ObjectGuid::Empty);
            ai->GetAiObjectContext()->GetValue<Unit*>("current target")->Set(nullptr);
            ai->ChangeEngine(BOT_STATE_NON_COMBAT);
        }
        if (leader->IsAlive())
            if (PlayerbotAI* ai = GET_PLAYERBOT_AI(leader))
            {
                ai->rpgInfo.ChangeToGoGrind(WorldPosition(mapId, x, y, z));
                if (ai->HasStrategy("grind", BOT_STATE_NON_COMBAT))
                    ai->ChangeStrategy("-grind", BOT_STATE_NON_COMBAT);
            }
        b.retreatUntilMs = g_now + 30 * IN_MILLISECONDS;
        return true;
    }

    // Burst sync (healer_first, Team.Burst): open a BurstMs window while the focus is locked down (stun / fear /
    // silence ...) or cut off from his team (the focus healer out of LoS / 40 yd of every other prey member, or a
    // damage focus out of LoS / 40 yd of his healer). Returns true when a window opened (publish now).
    bool UpdateBurst(Band& b, std::vector<Player*> const& prey, Player* focus)
    {
        if (!cfg.team.healerFirst || !cfg.team.burst || !focus || GameMs() < b.burstUntilGameMs)
            return false;
        char const* why = nullptr;
        if (BtPvp::IsControlled(focus))
            why = "locked down";
        else if (prey.size() > 1)
        {
            bool focusHealer = IsPreyHealer(focus);
            bool anyRelevant = false, cutOff = true;
            for (Player* e : prey)
            {
                if (e == focus || (!focusHealer && !IsPreyHealer(e)))
                    continue;
                anyRelevant = true;
                if (e->GetExactDist(focus) <= 40.0f && e->IsWithinLOSInMap(focus))
                {
                    cutOff = false;
                    break;
                }
            }
            if (anyRelevant && cutOff)
                why = focusHealer ? "out of his team's LoS" : "out of his healer's LoS";
        }
        if (!why)
            return false;
        b.burstUntilGameMs = GameMs() + cfg.team.burstMs;
        LOG_INFO("module", "[Warband] #{} burst on {} ({}, {:.0f}%)", b.id, focus->GetName(), why, focus->GetHealthPct());
        return true;
    }

    // healer_first: a member with nothing to do on the focus (immune to its damage type, out of reach, no focus)
    // hits whoever attacks it, else the closest prey member it can hurt; never one in our breakable CC, never the
    // off target the band is controlling.
    Player* FallbackVictim(Band const& b, Player* leader, Player* p, std::vector<Player*> const& prey, float reach)
    {
        auto usable = [&](Player* e)
        {
            return e && e->IsAlive() && std::find(prey.begin(), prey.end(), e) != prey.end() && !ImmuneFor(p, e) &&
                   !OurBreakableCc(leader, e) && (b.ccBots.empty() || e->GetGUID() != b.ccTarget);
        };
        Player* best = nullptr;
        float bd = reach;
        for (Unit* a : p->getAttackers())
        {
            Player* e = a ? a->GetCharmerOrOwnerPlayerOrPlayerItself() : nullptr;
            if (usable(e) && p->GetExactDist(e) <= bd)
            {
                bd = p->GetExactDist(e);
                best = e;
            }
        }
        if (best)
            return best;
        bd = reach;
        for (Player* e : prey)
            if (usable(e) && p->GetExactDist(e) <= bd)
            {
                bd = p->GetExactDist(e);
                best = e;
            }
        return best;
    }

    void TeamTick(Band& b, Player* leader, Player* tp, std::vector<Player*> const& enemies,
                  std::vector<Player*> const& own)
    {
        if (!b.engagedAtMs)
            b.engagedAtMs = g_now;
        std::vector<Player*> prey = CollectPrey(b, tp, enemies, own);
        float reach = 2.0f * cfg.engageYards;

        bool publish = false;
        if (!b.openerDone)
        {
            b.openerDone = true;
            if (cfg.team.opener)
            {
                b.openerUntilGameMs = GameMs() + cfg.team.openerMs;
                Opener(b, own);
            }
            publish = true;
        }

        if (cfg.team.healerFirst)
        {
            for (Player* e : prey)
                if (Reachable(own, e))
                    b.reachableAtMs[e->GetGUID().GetRawValue()] = g_now;
            ObserveDefensives(b, prey);
        }

        Player* focus = b.focus.IsEmpty() ? nullptr : ObjectAccessor::FindPlayer(b.focus);
        if (focus && (!focus->IsInWorld() || focus->GetMapId() != leader->GetMapId()))
            focus = nullptr;
        bool focusOk = focus && std::find(prey.begin(), prey.end(), focus) != prey.end();
        if (focusOk && cfg.team.healerFirst)  // re-pick at once when it dies / turns immune / gets our CC
            focusOk = !BandImmune(focus) && !OurBreakableCc(leader, focus);
        else if (focusOk)
            focusOk = !ArenaKillTargetValue::HasTurtleAura(focus) && MinDistTo(own, focus) <= reach;
        if (!focusOk || g_now >= b.nextFocusEvalMs)
        {
            b.nextFocusEvalMs = g_now + cfg.team.focusEvalMs;
            EvaluateTeam(b, leader, prey, own, focusOk ? focus : nullptr);
            focus = b.focus.IsEmpty() ? nullptr : ObjectAccessor::FindPlayer(b.focus);
            if (TryRetreat(b, leader, prey, own, focus))
                return;
            publish = true;
        }
        if (UpdateBurst(b, prey, focus))
            publish = true;
        if (publish)
            PublishTeam(b, prey);

        // Every non-healer on the focus; healers keep healing. legacy: else the closest attackable prey in reach;
        // healer_first: FallbackVictim (nobody idles, nobody breaks our CC).
        for (Player* p : own)
        {
            if (IsHealer(p))
                continue;
            Player* victim = nullptr;
            if (cfg.team.healerFirst)
            {
                victim = focus && p->GetExactDist(focus) <= reach && !ImmuneFor(p, focus) ? focus : nullptr;
                if (!victim)
                    victim = FallbackVictim(b, leader, p, prey, reach);
            }
            else
            {
                victim = focus && p->GetExactDist(focus) <= reach ? focus : nullptr;
                if (!victim)
                {
                    float bd = reach;
                    for (Player* e : prey)
                        if (!ArenaKillTargetValue::HasTurtleAura(e) && p->GetExactDist(e) <= bd)
                        {
                            bd = p->GetExactDist(e);
                            victim = e;
                        }
                }
            }
            if (!victim)
                continue;
            if (!p->IsValidAttackTarget(victim) && cfg.flagTarget)
                FlagPlayer(victim);
            AttackWith(p, victim);
        }
    }

    // The prey is in a safe hub: drop the team plan, stop every member and hold out of the hub (the leader backs
    // off to SafeHub.Radius + 40 yd when it is closer, else stands still; the members follow it).
    void BreakOffForHub(Band& b, Player* leader, Player* tp, std::vector<Player*> const& own)
    {
        bool const wasEngaged = b.engaged;
        b.hubHeld = true;
        b.engaged = false;
        BtTeam::Withdraw(b.id);
        b.focus = ObjectGuid::Empty;
        b.ccTarget = ObjectGuid::Empty;
        b.reachableAtMs.clear();
        b.returnTo = ObjectGuid::Empty;
        b.returnUntilMs = 0;
        b.burstUntilGameMs = 0;
        b.peeler = ObjectGuid::Empty;
        b.peelTarget = ObjectGuid::Empty;
        b.ccBots.clear();
        b.nextFocusEvalMs = 0;
        b.engagedAtMs = 0;
        b.openerUntilGameMs = 0;

        for (Player* p : own)
        {
            PlayerbotAI* ai = GET_PLAYERBOT_AI(p);
            if (!ai)
                continue;
            Unit* v = p->GetVictim();
            if (v && v->IsPlayer())
                p->AttackStop();
            if (p->GetTarget() == tp->GetGUID())
                p->SetSelection(ObjectGuid::Empty);
            AiObjectContext* ctx = ai->GetAiObjectContext();
            Unit* cur = ctx->GetValue<Unit*>("current target")->Get();
            if (cur && cur->IsPlayer())
                ctx->GetValue<Unit*>("current target")->Set(nullptr);
            if (!p->IsInCombat())
                ai->ChangeEngine(BOT_STATE_NON_COMBAT);
        }

        float const dist = leader->GetExactDist(tp);
        float const keep = cfg.safeHubRadius + 40.0f;
        if (PlayerbotAI* ai = GET_PLAYERBOT_AI(leader))
        {
            if (ai->HasStrategy("grind", BOT_STATE_NON_COMBAT))
                ai->ChangeStrategy("-grind", BOT_STATE_NON_COMBAT);
            if (leader->IsAlive() && dist < keep)
            {
                float dx = leader->GetPositionX() - tp->GetPositionX();
                float dy = leader->GetPositionY() - tp->GetPositionY();
                float len = std::sqrt(dx * dx + dy * dy);
                if (len < 1.0f)
                {
                    float o = leader->GetOrientation() + 3.14159265f;
                    dx = std::cos(o);
                    dy = std::sin(o);
                    len = 1.0f;
                }
                float x = tp->GetPositionX() + dx / len * keep;
                float y = tp->GetPositionY() + dy / len * keep;
                float z = leader->GetPositionZ();
                leader->UpdateGroundPositionZ(x, y, z);
                ai->rpgInfo.ChangeToGoGrind(WorldPosition(leader->GetMapId(), x, y, z));
            }
            else
            {
                ai->rpgInfo.ChangeToIdle();
                if (leader->IsAlive() && !leader->IsInCombat())
                {
                    leader->StopMoving();
                    leader->GetMotionMaster()->Clear();
                }
            }
        }
        LOG_INFO("module", "[Warband] #{} {} {} {}: he is in a safe hub ({:.0f} yd), holding until he leaves", b.id,
                 TeamName(b.team), wasEngaged ? "breaks off from" : "will not engage", tp->GetName(), dist);
    }

    // Members fighting a mob that attacks no band member (they pulled it on the way, or "dps assist" picked it) stop:
    // a band on its way to the prey does not fight the scenery. Mobs attacking the band are fought as usual.
    void DropStrayAggro(Band& b, Player* leader)
    {
        Unit* leaderVictim = leader->GetVictim();
        for (ObjectGuid const& g : b.members)
        {
            Player* p = ObjectAccessor::FindPlayer(g);
            if (!p || p == leader || !p->IsAlive() || !p->IsInCombat())
                continue;
            Unit* v = p->GetVictim();
            if (!v || v->GetTypeId() != TYPEID_UNIT || v->GetCharmerOrOwnerPlayerOrPlayerItself() || v == leaderVictim)
                continue;
            Unit* vv = v->GetVictim();
            Player* vp = vv ? vv->GetCharmerOrOwnerPlayerOrPlayerItself() : nullptr;
            if (vp && std::find(b.members.begin(), b.members.end(), vp->GetGUID()) != b.members.end())
                continue;  // it fights us: defend
            p->AttackStop();
            p->SetSelection(ObjectGuid::Empty);
            if (PlayerbotAI* ai = GET_PLAYERBOT_AI(p))
                ai->GetAiObjectContext()->GetValue<Unit*>("current target")->Set(nullptr);
            Dbg(Acore::StringFormat("#{} {} drops {} (a mob nobody of the band fights)", b.id, p->GetName(), v->GetName()));
        }
    }

    // After a hunter band's hunt (any end but "called off"): the dead are released, and the survivors either break up
    // or (AfterHunt.RoamPct) walk out of the players' sight and roam a spot AfterHunt.RoamYards+ away from every real
    // player in the zone for RoamMinMinutes..RoamMaxMinutes, fighting enemy bots (ambient world PvP), then dissolve.
    void AfterHunt(uint32 id)
    {
        Band* bp = FindBand(id);
        if (!bp)
            return;
        Band& b = *bp;
        std::string why = !b.finish.empty() ? b.finish : b.afterWhy;
        b.finish.clear();
        b.afterHunt = false;
        Player* leader = ObjectAccessor::FindPlayer(b.leader);
        if (!leader || !leader->IsInWorld() || !leader->IsAlive())
            return Dissolve(id, why + "; the band breaks up (leader dead)", false);
        std::vector<ObjectGuid> alive, dead;
        for (ObjectGuid const& g : b.members)
        {
            Player* p = ObjectAccessor::FindPlayer(g);
            (p && p->IsInWorld() && p->IsAlive() && p->GetMapId() == leader->GetMapId() ? alive : dead).push_back(g);
        }
        if (alive.size() < MIN_BAND || urand(1, 100) > cfg.roamPct)
            return Dissolve(id, Acore::StringFormat("{}; the band breaks up ({} alive)", why, uint32(alive.size())), false);

        Player* prey = ObjectAccessor::FindPlayer(b.forPlayer);
        Player* from = prey && prey->IsInWorld() && prey->GetMapId() == leader->GetMapId() ? prey : leader;
        float ang = from == leader ? frand(0.0f, 6.2831853f)
                                   : std::atan2(leader->GetPositionY() - prey->GetPositionY(),
                                                leader->GetPositionX() - prey->GetPositionX());
        float x, y, z;
        if (!FindSpot(from, cfg.roamYards, cfg.roamYards + 500.0f, ang, 1.6f, cfg.roamYards, x, y, z) &&
            !FindSpot(from, cfg.roamYards, cfg.roamYards + 800.0f, ang, 3.14159265f, cfg.roamYards, x, y, z))
            return Dissolve(id, why + "; the band breaks up (no roaming spot out of sight)", false);

        Group* grp = leader->GetGroup();
        for (ObjectGuid const& g : dead)
        {
            Player* p = ObjectAccessor::FindPlayer(g);
            if (grp && p && p->GetGroup() == grp)
                grp->RemoveMember(g);
            ReleaseMember(b, g, p);
        }
        b.members = alive;
        b.postHunt = true;
        b.relocating = true;
        b.relocateSinceMs = g_now;
        b.rx = x;
        b.ry = y;
        b.rz = z;
        b.roamUntilMs = g_now + uint64(urand(cfg.roamMinMin, cfg.roamMaxMin)) * MINUTE * IN_MILLISECONDS;
        b.dieAtMs = b.roamUntilMs;
        b.state = BandState::Roaming;
        b.engaged = false;
        b.retreatUntilMs = 0;
        RebuildMemberSet();
        if (PlayerbotAI* ai = GET_PLAYERBOT_AI(leader))
        {
            ai->rpgInfo.ChangeToGoGrind(WorldPosition(leader->GetMapId(), x, y, z));
            if (ai->HasStrategy("grind", BOT_STATE_NON_COMBAT))
                ai->ChangeStrategy("-grind", BOT_STATE_NON_COMBAT);
        }
        LOG_INFO("module", "[Warband] #{} {} after the hunt ({}): {} survivor(s) leave for a spot {:.0f} yd away, roam {} min",
                 b.id, TeamName(b.team), why, uint32(alive.size()), leader->GetExactDist(x, y, z),
                 uint32((b.roamUntilMs - g_now) / MINUTE / IN_MILLISECONDS));
    }

    // Sweep, roaming band after its hunt: walk off until no real player sees any member, then teleport to the spot.
    void PostHuntTick(Band& b, Player* leader)
    {
        if (!b.relocating)
            return;
        bool hidden = true;
        std::vector<Player*> alive;
        for (ObjectGuid const& g : b.members)
            if (Player* p = ObjectAccessor::FindPlayer(g); p && p->IsInWorld() && p->IsAlive())
            {
                alive.push_back(p);
                if (p->GetMapId() != leader->GetMapId() || p->IsBeingTeleported() || !HiddenFromReals(p))
                    hidden = false;
            }
        if (!hidden || alive.empty())
        {
            if (leader->IsAlive() && !leader->IsInCombat())
                if (PlayerbotAI* ai = GET_PLAYERBOT_AI(leader))
                    ai->rpgInfo.ChangeToGoGrind(WorldPosition(leader->GetMapId(), b.rx, b.ry, b.rz));
            return;
        }
        for (Player* p : alive)
            if (!p->IsInCombat() || p == leader || !p->GetVictim() || !p->GetVictim()->IsPlayer())
                PlaceAt(p, b.rx, b.ry, b.rz, leader->GetOrientation());
        b.relocating = false;
        RebuildMemberSet();
        if (PlayerbotAI* ai = GET_PLAYERBOT_AI(leader))
        {
            ai->rpgInfo.ChangeToIdle();
            if (!ai->HasStrategy("grind", BOT_STATE_NON_COMBAT))
                ai->ChangeStrategy("+grind", BOT_STATE_NON_COMBAT);
        }
        LOG_INFO("module", "[Warband] #{} {} out of sight after {} s: relocated to its roaming spot ({} members, {} min left)",
                 b.id, TeamName(b.team), uint32((g_now - b.relocateSinceMs) / IN_MILLISECONDS), uint32(alive.size()),
                 uint32(b.roamUntilMs > g_now ? (b.roamUntilMs - g_now) / MINUTE / IN_MILLISECONDS : 0));
    }

    // The prey died to the band (b.preyDeadAtMs): keep fighting his companions that are still fighting the band
    // (fought it within ParticipateSec, alive, within PreyRadius of a living member) for at most SettleSec, then
    // decide (EndHunt counts the dead on both sides). A solo prey, or a group that never fought, decides at once.
    void SettleTick(Band& b, Player* leader, Player* tp)
    {
        std::vector<Player*> own;
        for (ObjectGuid const& g : b.members)
            if (Player* p = ObjectAccessor::FindPlayer(g))
                if (p->IsInWorld() && p->IsAlive() && p->GetMapId() == leader->GetMapId())
                    own.push_back(p);
        NoteParticipants(b, tp, own);
        std::vector<Player*> fighting;
        for (auto const& [raw, ms] : b.preyParts)
        {
            if (raw == b.targetPlayer.GetRawValue() || g_now - ms > cfg.participateMs)
                continue;
            Player* c = ObjectAccessor::FindPlayer(ObjectGuid(raw));
            if (c && c->IsInWorld() && c->IsAlive() && c->GetMapId() == leader->GetMapId() && !own.empty() &&
                MinDistTo(own, c) <= cfg.team.preyRadius)
                fighting.push_back(c);
        }
        uint32 const secs = uint32((g_now - b.preyDeadAtMs) / IN_MILLISECONDS);
        if (own.empty())
        {
            EndHunt(b, Acore::StringFormat("prey killed, then the band was wiped ({} s later)", secs), true);
            return;
        }
        if (fighting.empty())
            return EndHunt(b, secs ? Acore::StringFormat("prey killed, his group's fight settled after {} s", secs)
                                   : std::string("prey killed"),
                           true);
        if (g_now - b.preyDeadAtMs >= cfg.settleMs)
            return EndHunt(b, Acore::StringFormat("prey killed, {} companion(s) still fighting after {} s",
                                                  uint32(fighting.size()), secs),
                           true);
        // Fight on: the team plan with the fighting companions as targets (no prey group lookup around his corpse:
        // a companion that never fought is left alone; one that attacks a member joins through CollectPrey).
        if (cfg.team.enable)
            return TeamTick(b, leader, nullptr, fighting, own);
        for (Player* p : own)
        {
            if (IsHealer(p))
                continue;
            Player* victim = nullptr;
            float bd = 2.0f * cfg.engageYards;
            for (Player* e : fighting)
                if (p->GetExactDist(e) <= bd)
                {
                    bd = p->GetExactDist(e);
                    victim = e;
                }
            if (!victim)
                continue;
            if (!p->IsValidAttackTarget(victim) && cfg.flagTarget)
                FlagPlayer(victim);
            AttackWith(p, victim);
        }
    }

    // Farthest alive member from the leader (own = the alive members on the leader's map, leader included).
    float MaxSpread(Player* leader, std::vector<Player*> const& own)
    {
        float maxD = 0.0f;
        for (Player* p : own)
            if (p != leader)
                maxD = std::max(maxD, p->GetExactDist(leader));
        return maxD;
    }

    // "spread 42 yd: Ann 42, Bob 9 ..." (members over TOGETHER_YARDS named) for the arrival log lines.
    std::string SpreadDesc(Player* leader, std::vector<Player*> const& own)
    {
        std::string out;
        for (Player* p : own)
            if (p != leader && p->GetExactDist(leader) > TOGETHER_YARDS)
                out += Acore::StringFormat("{}{} {:.0f}{}", out.empty() ? "" : ", ", p->GetName(), p->GetExactDist(leader),
                                           p->IsInCombat() ? " (in combat)" : "");
        return Acore::StringFormat("{} alive, spread {:.0f} yd{}{}", uint32(own.size()), MaxSpread(leader, own),
                                   out.empty() ? "" : ": ", out);
    }

    // Approach cheat (owner 2026-11-16: fine as long as he never sees it): members more than minYards from the leader,
    // alive and out of combat, are teleported next to it when neither they nor the leader are on a real player's screen.
    uint32 PullStragglers(Band& b, Player* leader, std::vector<Player*> const& own, float minYards, char const* why)
    {
        if (!cfg.pullStragglers || leader->IsBeingTeleported() || leader->IsInFlight() || !HiddenFromReals(leader))
            return 0;
        uint32 n = 0;
        std::string names;
        for (Player* p : own)
        {
            if (p == leader || p->IsInCombat() || p->IsBeingTeleported() || p->IsInFlight() ||
                p->GetExactDist(leader) <= minYards || !HiddenFromReals(p))
                continue;
            names += Acore::StringFormat("{}{} ({:.0f} yd)", names.empty() ? "" : ", ", p->GetName(),
                                         p->GetExactDist(leader));
            // a few yards behind the leader, away from the prey
            float const o = leader->GetOrientation();
            PlaceAt(p, leader->GetPositionX() - 3.0f * std::cos(o), leader->GetPositionY() - 3.0f * std::sin(o),
                    leader->GetPositionZ(), o);
            ++n;
        }
        if (n)
        {
            b.pulledTotal += n;
            LOG_INFO("module", "[Warband] #{} {} {}: pulled {} straggler(s) to leader {} out of sight: {}", b.id,
                     TeamName(b.team), why, n, leader->GetName(), names);
        }
        return n;
    }

    // Hunting bands: steering and engagement (every FAST_TICK_MS).
    void HuntTick(Band& b)
    {
        Player* leader = ObjectAccessor::FindPlayer(b.leader);
        if (!leader || !leader->IsInWorld())
            return;  // the sweep dissolves it

        // Resolve the target position and the list of enemies.
        Player* tp = nullptr;
        std::vector<Player*> enemies;
        if (!b.targetPlayer.IsEmpty())
        {
            tp = ObjectAccessor::FindPlayer(b.targetPlayer);
            if (!tp || !tp->IsInWorld() || tp->GetMapId() != leader->GetMapId())
                return EndHunt(b, b.preyDeadAtMs ? "prey killed (he left after his death)" : "target gone", false);
            if (b.preyDeadAtMs)  // killed: finishing his companions (a resurrection changes nothing)
                return SettleTick(b, leader, tp);
            if (!tp->IsAlive())
            {
                // Kill credit: a member damaged him within KILL_CREDIT_MS (then the fight was on, whatever the
                // band thought: live 2026-11-08 the player attacked a band that was still approaching, it killed
                // his party and the hunt ended as "target died" with no notoriety change). Anything else (mobs,
                // falling, other players) is no outcome at all.
                if (!BandHitRecently(b.members, tp->GetGUID()))
                    return EndHunt(b, b.engaged ? "target died (not by the band)" : "target died", false, false);
                if (!b.engaged)
                {
                    b.engaged = true;
                    LOG_INFO("module", "[Warband] #{} {} engaged by its kill on {}", b.id, TeamName(b.team), tp->GetName());
                }
                // Killed. Not decided yet (live 2026-11-16: Red's whole group died seconds after him, but the
                // outcome was taken at his death, "companions still alive", no tier loss): the band settles the
                // fight with his companions still fighting it (SettleTick), then the tally decides (EndHunt).
                b.preyDeadAtMs = g_now;
                LOG_INFO("module", "[Warband] #{} {} killed {}; settling the fight with his group (up to {} s)", b.id,
                         TeamName(b.team), tp->GetName(), cfg.settleMs / IN_MILLISECONDS);
                return SettleTick(b, leader, tp);
            }
            if (!b.forced && (tp->IsInFlight() || !LocationAllowed(tp)))
                return EndHunt(b, "target escaped (flight / safe area)", false);
            enemies.push_back(tp);
        }
        else if (Band* o = FindBand(b.targetBand))
        {
            for (ObjectGuid const& g : o->members)
                if (Player* e = ObjectAccessor::FindPlayer(g))
                    if (e->IsInWorld() && e->IsAlive() && e->GetMapId() == leader->GetMapId())
                        enemies.push_back(e);
            if (enemies.empty())
                return EndHunt(b, "enemy band wiped", b.engaged);
            tp = ObjectAccessor::FindPlayer(o->leader);
            if (!tp || !tp->IsAlive() || tp->GetMapId() != leader->GetMapId())
                tp = enemies.front();
        }
        else
            return EndHunt(b, "enemy band gone", false);

        // Own side alive?
        std::vector<Player*> own;
        for (ObjectGuid const& g : b.members)
            if (Player* p = ObjectAccessor::FindPlayer(g))
                if (p->IsInWorld() && p->IsAlive() && p->GetMapId() == leader->GetMapId())
                    own.push_back(p);
        if (own.empty())  // everyone dead at once: defeated, even if some get resurrected later
        {
            EndHunt(b, "band wiped", false);
            if (b.finish.empty())
                b.finish = "defeated: band wiped";
            return;
        }

        float dist = leader->GetExactDist(tp);
        uint64 timeoutMs = uint64(cfg.huntTimeoutSec) * IN_MILLISECONDS;
        if (b.engaged && leader->IsInCombat())
            timeoutMs *= 2;  // let a running fight finish
        if (g_now - b.huntStartMs > timeoutMs)  // a prey that sat it out in a safe hub earns no notoriety
            return b.hubHeld ? EndHunt(b, "timeout (prey stayed in a safe hub)", false, false)
                             : EndHunt(b, "timeout", false);
        if (!b.forced && dist > 2.0f * cfg.huntRadius)
            return EndHunt(b, Acore::StringFormat("target out of range ({:.0f} yd)", dist), false);

        // Keep the prey flagged during the hunt (refresh the 5-min timer).
        if (cfg.flagTarget && g_now - b.lastFlagMs > 30 * IN_MILLISECONDS)
        {
            b.lastFlagMs = g_now;
            for (Player* e : enemies)
                FlagPlayer(e);
        }

        // Safe hub: never start on a prey in a town / rest area; an engaged band breaks off after SafeHub.GraceMs
        // unless he struck us first within SafeHub.DefendSec. The hunt resumes when he leaves (until its timeout).
        if (!b.targetPlayer.IsEmpty() && !b.forced && cfg.safeHubEnable)
        {
            if ((!b.engaged || b.hubHeld) && ai::pvp::safehub::IsAttackingBotOrGroup(tp, leader))
                b.preyStruckMs = g_now;
            bool const defending = b.preyStruckMs && g_now - b.preyStruckMs < cfg.safeHubDefendMs;
            if (InSafeHub(tp) && !defending)
            {
                if (!b.hubSinceMs)
                    b.hubSinceMs = g_now;
                if (b.hubHeld)
                    return;  // holding: no steering, no attacks
                if (!b.engaged || g_now - b.hubSinceMs >= cfg.safeHubGraceMs)
                    return BreakOffForHub(b, leader, tp, own);
                // engaged, still within the grace: keep fighting
            }
            else
            {
                if (b.hubHeld)
                {
                    b.hubHeld = false;
                    b.lastSteerMs = 0;  // steer again right away
                    b.regroupStartMs = 0;
                    b.regrouped = false;
                    LOG_INFO("module", "[Warband] #{} {} resumes the hunt on {} ({})", b.id, TeamName(b.team),
                             tp->GetName(), defending ? "he attacked the band" : "he left the safe hub");
                }
                b.hubSinceMs = 0;
            }
        }

        // Someone already fighting the prey (they struck first, or a member got in range): everyone goes in now.
        if (!b.engaged)
            for (Player* p : own)
            {
                Unit* v = p->GetVictim();
                if (p->IsInCombat() && v && std::find(enemies.begin(), enemies.end(), v) != enemies.end())
                {
                    b.engaged = true;
                    LOG_INFO("module", "[Warband] #{} engages {:.0f} yd out: {} is already fighting {} ({})", b.id,
                             dist, p->GetName(), v->GetName(), SpreadDesc(leader, own));
                    break;
                }
                for (Player* e : enemies)
                    if (e->GetVictim() == p)
                    {
                        b.engaged = true;
                        LOG_INFO("module", "[Warband] #{} engages {:.0f} yd out: {} attacked {} ({})", b.id, dist,
                                 e->GetName(), p->GetName(), SpreadDesc(leader, own));
                        break;
                    }
                if (b.engaged)
                    break;
            }

        // Lost members on the way (dead / dropped) and fell below MinHuntSize before engaging: call it off without
        // a verdict, let the band refill, and free the prey for the next hunt (no cooldown, no notoriety change).
        // MinEngageSize (default 4, below the formation strength MinHuntSize): a band that lost its 5th on the way goes on.
        if (!b.engaged && !b.forced && !b.targetPlayer.IsEmpty() && own.size() < cfg.minEngageSize)
        {
            ObjectGuid prey = b.targetPlayer;
            EndHunt(b, Acore::StringFormat("called off: {} alive, needs {} to engage (refilling)", uint32(own.size()),
                                           cfg.minEngageSize),
                    false, false);
            b.afterHunt = false;  // a hunter band refills and hunts him again
            g_playerCooldown.erase(prey.GetRawValue());
            return;
        }
        if (!b.engaged && cfg.lockMembers)
            DropStrayAggro(b, leader);

        // Notoriety: the band never engages before its members are empowered. The queue normally finishes within a
        // few world ticks of the commit; whatever is still queued is done now (alive, out of combat). Members that
        // cannot be done yet (in combat / teleporting) hold the band for at most EMPOWER_HOLD_MAX_MS.
        if (!b.engaged && !b.targetPlayer.IsEmpty() && b.empowerHoldMs != EMPOWER_HOLD_GAVE_UP &&
            std::any_of(g_empowerQueue.begin(), g_empowerQueue.end(), [&b](EmpowerJob const& j) { return j.bandId == b.id; }))
        {
            uint32 left = FlushEmpowerFor(b);
            if (left)
            {
                if (!b.empowerHoldMs)
                {
                    b.empowerHoldMs = g_now;
                    if (leader->IsAlive() && !leader->IsInCombat())
                    {
                        if (PlayerbotAI* ai = GET_PLAYERBOT_AI(leader))
                            ai->rpgInfo.ChangeToIdle();
                        leader->StopMoving();
                        leader->GetMotionMaster()->Clear();
                    }
                    LOG_INFO("module", "[Warband] #{} {} holds {:.0f} yd from {}: {} member(s) still to empower", b.id,
                             TeamName(b.team), dist, tp->GetName(), left);
                }
                if (g_now - b.empowerHoldMs < EMPOWER_HOLD_MAX_MS)
                    return;
                b.empowerHoldMs = EMPOWER_HOLD_GAVE_UP;
                b.lastSteerMs = 0;
                LOG_INFO("module", "[Warband] #{} {} goes on with {} member(s) not yet empowered (busy for {} s)", b.id,
                         TeamName(b.team), left, EMPOWER_HOLD_MAX_MS / IN_MILLISECONDS);
            }
            else if (b.empowerHoldMs)
            {
                b.empowerHoldMs = 0;
                b.lastSteerMs = 0;  // steer again right away
            }
        }

        // Regroup: stop RegroupYards short of the prey (out of his sight) until the band is together - stragglers are
        // pulled to the leader while neither is seen by a real player - (or RegroupMaxSec passed), then go in as one.
        if (!b.engaged && !b.regrouped && dist <= cfg.regroupYards && leader->IsAlive() && !leader->IsInCombat())
        {
            if (!b.regroupStartMs)
            {
                b.regroupStartMs = g_now;
                if (PlayerbotAI* ai = GET_PLAYERBOT_AI(leader))
                    ai->rpgInfo.ChangeToIdle();
                leader->StopMoving();
                leader->GetMotionMaster()->Clear();
                LOG_INFO("module", "[Warband] #{} {} regroups {:.0f} yd from {}: {}", b.id, TeamName(b.team), dist,
                         tp->GetName(), SpreadDesc(leader, own));
            }
            PullStragglers(b, leader, own, TOGETHER_YARDS, "regroup");
            float const spread = MaxSpread(leader, own);
            bool const together = spread <= TOGETHER_YARDS;
            if (!together && g_now - b.regroupStartMs < cfg.regroupMaxMs)
                return;  // hold position, followers catch up
            b.regrouped = true;
            b.lastSteerMs = 0;  // steer again right away
            LOG_INFO("module", "[Warband] #{} {} regrouped after {} s ({}), moving in on {} ({:.0f} yd)", b.id,
                     TeamName(b.team), uint32((g_now - b.regroupStartMs) / IN_MILLISECONDS),
                     together ? "together" : Acore::StringFormat("timeout, {}", SpreadDesc(leader, own)), tp->GetName(),
                     dist);
        }

        // Closing in: nobody runs ahead alone - the leader waits (at most PaceMaxSec at a time) while an alive member
        // that is not fighting lags PaceYards behind; a hidden straggler is pulled up.
        if (!b.engaged && b.regrouped && dist > cfg.engageYards && leader->IsAlive() && !leader->IsInCombat())
        {
            if (MaxSpread(leader, own) > cfg.paceYards)
                PullStragglers(b, leader, own, cfg.paceYards, "pace");
            if (MaxSpread(leader, own) > cfg.paceYards)
            {
                if (!b.paceSinceMs)
                {
                    b.paceSinceMs = g_now;
                    if (PlayerbotAI* ai = GET_PLAYERBOT_AI(leader))
                        ai->rpgInfo.ChangeToIdle();
                    leader->StopMoving();
                    leader->GetMotionMaster()->Clear();
                    LOG_INFO("module", "[Warband] #{} {} waits {:.0f} yd from {} for its stragglers: {}", b.id,
                             TeamName(b.team), dist, tp->GetName(), SpreadDesc(leader, own));
                }
                if (g_now - b.paceSinceMs < cfg.paceMaxMs)
                    return;
            }
            else if (b.paceSinceMs)
            {
                b.paceSinceMs = 0;
                b.lastSteerMs = 0;
            }
        }

        if (!b.engaged && dist <= cfg.engageYards)
        {
            b.engaged = true;
            LOG_INFO("module", "[Warband] #{} {} engages {} ({:.0f} yd; {}; {} straggler(s) pulled on the way)", b.id,
                     TeamName(b.team), tp->GetName(), dist, SpreadDesc(leader, own), b.pulledTotal);
        }

        // BotChat: one "engage" line per player hunt, once the band has picked its first focus (or after 3 s)
        if (b.engaged && !b.engageEventSent && !b.targetPlayer.IsEmpty() && !cfg.eventFile.empty() &&
            (!b.firstFocusName.empty() || !cfg.team.enable || (b.engagedAtMs && g_now - b.engagedAtMs >= 3000)))
        {
            b.engageEventSent = true;
            WriteBandEvent(BandEventHead("engage", b, tp, SummarizeBand(b)) +
                           Acore::StringFormat(",\"focus\":\"{}\",\"tier\":{},\"levelBonus\":{}}}",
                                               JsonEsc(b.firstFocusName), GetTier(b.targetPlayer),
                                               TierLevelBonus(GetTier(b.targetPlayer))));
        }

        if (!b.engaged)
        {
            // Steer the leader (members follow it).
            if (g_now - b.lastSteerMs >= STEER_MS && leader->IsAlive() && !leader->IsInCombat())
            {
                b.lastSteerMs = g_now;
                float x = tp->GetPositionX(), y = tp->GetPositionY(), z = tp->GetPositionZ();
                if (tp->isMoving())
                {
                    float o = tp->GetOrientation();
                    x += 6.0f * std::cos(o);
                    y += 6.0f * std::sin(o);
                    tp->UpdateGroundPositionZ(x, y, z);
                }
                if (PlayerbotAI* ai = GET_PLAYERBOT_AI(leader))
                {
                    ai->rpgInfo.ChangeToGoGrind(WorldPosition(tp->GetMapId(), x, y, z));
                    if (ai->HasStrategy("grind", BOT_STATE_NON_COMBAT))
                        ai->ChangeStrategy("-grind", BOT_STATE_NON_COMBAT);
                }
            }
            return;
        }

        if (!b.targetPlayer.IsEmpty())
            NoteParticipants(b, tp, own);

        if (cfg.team.enable)
            return TeamTick(b, leader, tp, enemies, own);

        // Engaged: every alive member attacks directly (healers keep healing).
        for (Player* p : own)
        {
            if (IsHealer(p))
                continue;
            Player* victim = nullptr;
            if (!b.targetPlayer.IsEmpty())
                victim = tp;
            else
            {
                float bd = 1e9f;
                for (Player* e : enemies)
                {
                    float d = p->GetExactDist(e);
                    if (d < bd)
                    {
                        bd = d;
                        victim = e;
                    }
                }
            }
            if (!victim || p->GetExactDist(victim) > 2.0f * cfg.engageYards)
                continue;
            if (!p->IsValidAttackTarget(victim) && cfg.flagTarget)
                FlagPlayer(victim);
            AttackWith(p, victim);
        }
    }

    // ------------------------------------------------------------------------------------------------ upkeep
    bool RealPlayerInZone(uint32 mapId, uint32 zoneId)
    {
        for (RealPlayerInfo const& rp : g_realPlayers)
            if (rp.mapId == mapId && rp.zoneId == zoneId)
                return true;
        return false;
    }

    // Returns false when the band was dissolved.
    bool MaintainBand(uint32 id)
    {
        Band& b = g_bands[id];
        Player* leader = ObjectAccessor::FindPlayer(b.leader);
        if (!leader || !leader->IsInWorld())
            return Dissolve(id, "leader offline"), false;
        if (leader->GetMapId() != b.mapId || leader->GetMap()->Instanceable() || leader->InBattleground())
            return Dissolve(id, "leader left the map"), false;
        Group* grp = leader->GetGroup();
        if (!grp || grp->GetLeaderGUID() != b.leader)
            return Dissolve(id, "group lost"), false;
        b.zoneId = leader->GetZoneId();

        if (g_now >= b.dieAtMs && !(b.state == BandState::Hunting && b.engaged))
            return Dissolve(id, b.postHunt ? "roamed its time after the hunt" : "lifetime over"), false;

        // Members: drop the ones that left / strayed (recall them first while nobody sees it); re-apply AI tweaks.
        uint32 alive = 0, gathered = 0;
        std::vector<ObjectGuid> keep;
        std::vector<Player*> recruits;
        bool const fighting = b.state == BandState::Hunting && b.engaged;
        bool const leaderHidden = cfg.lockMembers && leader->IsAlive() && !leader->IsInFlight() &&
                                  !leader->IsBeingTeleported() && HiddenFromReals(leader);
        for (ObjectGuid const& g : b.members)
        {
            Player* p = ObjectAccessor::FindPlayer(g);
            if (!p || !p->IsInWorld() || p->GetGroup() != grp)
            {
                ReleaseMember(b, g, p);
                LOG_INFO("module", "[Warband] #{} {} lost member {} ({})", b.id, TeamName(b.team),
                         p ? p->GetName() : g.ToString(), !p || !p->IsInWorld() ? "offline" : "left the group");
                continue;
            }
            // Recall (LockMembers): a member far from its leader, out of combat, both out of every real player's sight,
            // is teleported back (graveyard revives, a member stuck on terrain, a lagging follower).
            if (p != leader && leaderHidden && !fighting && p->IsAlive() && p->GetMapId() == leader->GetMapId() &&
                !p->IsInCombat() && !p->IsBeingTeleported() && !p->IsInFlight() &&
                p->GetExactDist(leader) > cfg.recallYards && HiddenFromReals(p))
            {
                LOG_INFO("module", "[Warband] #{} {} recalls {} ({:.0f} yd from leader {}, out of sight)", b.id,
                         TeamName(b.team), p->GetName(), p->GetExactDist(leader), leader->GetName());
                PlaceAt(p, leader->GetPositionX(), leader->GetPositionY(), leader->GetPositionZ(), leader->GetOrientation());
            }
            else if (p != leader && (p->GetMapId() != leader->GetMapId() ||
                                     (p->IsAlive() && leader->IsAlive() && p->GetExactDist(leader) > DROP_YARDS)))
            {
                // Removing would leave fewer than MIN_BAND: try to recruit a replacement first (not mid-hunt).
                if (grp->GetMembersCount() <= MIN_BAND && b.state != BandState::Hunting && !b.postHunt)
                {
                    std::vector<Player*> r = Recruit(b, leader, grp, 1);
                    recruits.insert(recruits.end(), r.begin(), r.end());
                }
                if (grp->GetMembersCount() <= MIN_BAND)
                    return Dissolve(id, Acore::StringFormat("member {} strayed, too few left and no recruit nearby",
                                                            p->GetName())),
                           false;
                LOG_INFO("module", "[Warband] #{} {} drops {} ({}, {:.0f} yd from leader {})", b.id, TeamName(b.team),
                         p->GetName(), p->GetMapId() != leader->GetMapId() ? "other map" : "too far",
                         p->GetMapId() == leader->GetMapId() ? p->GetExactDist(leader) : -1.0f, leader->GetName());
                grp->RemoveMember(g);
                ReleaseMember(b, g, p);
                continue;
            }
            keep.push_back(g);
            ApplyMemberAI(b, p, leader, false);
            if (p->IsAlive())
            {
                ++alive;
                if (p == leader || p->GetExactDist(leader) < 30.0f)
                    ++gathered;
                if (p != leader && p->GetExactDist(leader) > RESTEER_YARDS && !p->IsInCombat())
                    if (PlayerbotAI* ai = GET_PLAYERBOT_AI(p))
                        ai->rpgInfo.ChangeToIdle();  // follow is what brings it back
            }
        }
        b.members.swap(keep);
        RebuildMemberSet();
        if (!recruits.empty())
            AdoptRecruits(b, recruits, "replacing a straggler");
        if (b.members.size() < MIN_BAND)
            return Dissolve(id, "fewer than 3 members"), false;

        // Refill (BotTactics.Warband.MinHuntSize / RecruitTimeoutSec): a band below BandSize recruits idle bots near
        // its leader while it is not hunting; below MinHuntSize it does not hunt, and it dissolves when it cannot get
        // back to MinHuntSize within RecruitTimeoutSec.
        if ((b.state == BandState::Gathering || b.state == BandState::Roaming) && !b.postHunt)
        {
            if (b.members.size() < cfg.bandSize)
                AdoptRecruits(b, Recruit(b, leader, grp, cfg.bandSize - uint32(b.members.size())), "refill");
            if (b.members.size() < cfg.minHuntSize)
            {
                if (!b.shortSinceMs)
                    b.shortSinceMs = g_now;
                else if (g_now - b.shortSinceMs > uint64(cfg.recruitTimeoutSec) * IN_MILLISECONDS)
                    return Dissolve(id, Acore::StringFormat("could not recruit to {} members in {} s (has {})",
                                                            cfg.minHuntSize, cfg.recruitTimeoutSec,
                                                            uint32(b.members.size()))),
                           false;
            }
            else if (b.shortSinceMs)
            {
                b.shortSinceMs = 0;
                LOG_INFO("module", "[Warband] #{} {} at hunting strength: {}/{} members", b.id, TeamName(b.team),
                         uint32(b.members.size()), cfg.bandSize);
            }
        }

        if (alive == 0)
        {
            if (!b.wipedSinceMs)
                b.wipedSinceMs = g_now;
            else if (g_now - b.wipedSinceMs > WIPE_DISSOLVE_MS)
                return Dissolve(id, "wiped"), false;
        }
        else
            b.wipedSinceMs = 0;

        if (!leader->IsAlive())
        {
            if (!b.leaderDeadSinceMs)
                b.leaderDeadSinceMs = g_now;
            else if (g_now - b.leaderDeadSinceMs > LEADER_DEAD_DISSOLVE_MS)
                return Dissolve(id, "leader dead too long"), false;
        }
        else
            b.leaderDeadSinceMs = 0;

        if (!RealPlayerInZone(b.mapId, b.zoneId))
        {
            if (!b.noPlayerSinceMs)
                b.noPlayerSinceMs = g_now;
            else if (g_now - b.noPlayerSinceMs > NO_PLAYER_DISSOLVE_MS)
                return Dissolve(id, "no real player in the zone"), false;
        }
        else
            b.noPlayerSinceMs = 0;

        switch (b.state)
        {
            case BandState::Gathering:
                if (cfg.lockMembers)
                    DropStrayAggro(b, leader);
                if (b.gatherStartMs != g_now && (gathered >= alive || g_now - b.gatherStartMs > GATHER_MAX_MS))
                {
                    b.state = BandState::Roaming;
                    Dbg(Acore::StringFormat("#{} gathered ({}/{})", b.id, gathered, alive));
                }
                break;
            case BandState::Resting:
                if (b.retreatUntilMs && g_now >= b.retreatUntilMs)
                {
                    b.retreatUntilMs = 0;  // got away: the leader goes back to levelling
                    if (PlayerbotAI* ai = GET_PLAYERBOT_AI(leader))
                    {
                        ai->rpgInfo.ChangeToIdle();
                        if (!ai->HasStrategy("grind", BOT_STATE_NON_COMBAT))
                            ai->ChangeStrategy("+grind", BOT_STATE_NON_COMBAT);
                    }
                }
                if (g_now >= b.restUntilMs)
                    b.state = BandState::Roaming;
                break;
            case BandState::Roaming:
                if (b.postHunt)
                    PostHuntTick(b, leader);
                else
                    EvaluateHunt(b, leader);
                break;
            case BandState::Hunting:
                break;
        }
        return true;
    }

    void Sweep()
    {
        // Snapshot of the real players (no PlayerbotAI attached).
        g_realPlayers.clear();
        for (auto const& [guid, p] : ObjectAccessor::GetPlayers())
        {
            if (!p || !p->IsInWorld() || !IsRealPlayer(p))
                continue;
            g_realPlayers.push_back({p->GetGUID(), p->GetMapId(), p->GetZoneId(), p->GetTeamId(), uint8(p->GetLevel())});
        }

        std::vector<uint32> ids;
        for (auto const& [id, b] : g_bands)
            ids.push_back(id);
        for (uint32 id : ids)
            if (g_bands.count(id))
                MaintainBand(id);

        if (cfg.hunterFormation)
            HunterFormationPass();
        else
            FormationPass();

        // Expire old bookkeeping.
        PruneVeto();
        for (auto it = g_playerCooldown.begin(); it != g_playerCooldown.end();)
            it = it->second <= g_now ? g_playerCooldown.erase(it) : std::next(it);
        for (auto it = g_playerDiedToBand.begin(); it != g_playerDiedToBand.end();)
            it = g_now - it->second > RECENT_DEATH_MS ? g_playerDiedToBand.erase(it) : std::next(it);
    }

    // The real player a contact is about: him, or the real player grouped with that bot (his party's bots).
    Player* RealPlayerBehind(Player* o)
    {
        if (IsRealPlayer(o))
            return o;
        Group* g = o->GetGroup();
        if (!g)
            return nullptr;
        Player* best = nullptr;
        for (GroupReference* ref = g->GetFirstMember(); ref; ref = ref->next())
            if (Player* m = ref->GetSource())
                if (m->IsInWorld() && m->GetMapId() == o->GetMapId() && IsRealPlayer(m) &&
                    (!best || m->GetGUID() == g->GetLeaderGUID()))
                    best = m;
        return best;
    }

    // Drain the PvP contacts recorded on the map threads (before the hunts tick, so a kill in the same second
    // already finds its hunt engaged). A band hunting that player becomes engaged at once (approach, regroup,
    // empowering hold - it does not matter who struck first); a band that was not hunting him (or only
    // approaching someone else / another band) starts an engaged hunt on him. A band already engaged elsewhere
    // just defends itself through its normal combat AI.
    void ProcessContacts()
    {
        std::vector<PvpContact> list;
        {
            std::lock_guard<std::mutex> lock(g_contactLock);
            list.swap(g_contacts);
            uint64 const now = ContactNowMs();
            if (g_contactSeen.size() > 256 || g_lastBandHit.size() > 256)
            {
                for (auto it = g_contactSeen.begin(); it != g_contactSeen.end();)
                    it = now - it->second > 60000 ? g_contactSeen.erase(it) : std::next(it);
                for (auto it = g_lastBandHit.begin(); it != g_lastBandHit.end();)
                    it = now - it->second.atMs > 60000 ? g_lastBandHit.erase(it) : std::next(it);
            }
        }
        for (PvpContact const& c : list)
        {
            Band* b = nullptr;
            for (auto& [id, x] : g_bands)
                if (std::any_of(x.members.begin(), x.members.end(),
                                [&c](ObjectGuid const& g) { return g.GetRawValue() == c.member; }))
                {
                    b = &x;
                    break;
                }
            if (!b)
                continue;
            Player* m = ObjectAccessor::FindPlayer(ObjectGuid(c.member));
            Player* o = ObjectAccessor::FindPlayer(ObjectGuid(c.other));
            if (!m || !o || !o->IsInWorld())
                continue;
            // A companion of the hunted player that hit / was hit by the band: he took part (fight outcome tally).
            if (b->state == BandState::Hunting && !b->targetPlayer.IsEmpty() && o->GetGUID() != b->targetPlayer &&
                InPreyGroup(ObjectAccessor::FindPlayer(b->targetPlayer), o))
                b->preyParts[c.other] = g_now;
            Player* r = RealPlayerBehind(o);
            if (!r || r->IsGameMaster() || r->GetTeamId() == b->team)
                continue;  // bot vs bot world PvP, or a GM: not a band fight
            std::string const what = c.memberHit ? Acore::StringFormat("{} hit {}", m->GetName(), o->GetName())
                                                 : Acore::StringFormat("{} attacked {}", o->GetName(), m->GetName());
            if (b->state == BandState::Hunting && b->targetPlayer == r->GetGUID())
            {
                if (!b->engaged)
                {
                    b->engaged = true;
                    LOG_INFO("module", "[Warband] #{} {} engaged by contact with {}'s group before closing in: {}", b->id,
                             TeamName(b->team), r->GetName(), what);
                }
                continue;
            }
            if (b->state == BandState::Hunting && b->engaged)
                continue;
            if (!b->finish.empty())
                continue;  // decided, being dissolved
            Player* leader = ObjectAccessor::FindPlayer(b->leader);
            if (!leader || !leader->IsInWorld() || leader->GetMapId() != r->GetMapId())
                continue;
            if (b->state == BandState::Hunting)
                EndHunt(*b, Acore::StringFormat("broke off: {} started a fight", r->GetName()), false, false);
            CommitPlayer(*b, leader, r, false, (c.memberHit ? "it struck first: " : "attacked: ") + what);
        }
    }

    void FastTick()
    {
        ProcessContacts();
        std::vector<uint32> ids;
        for (auto const& [id, b] : g_bands)
            if (b.state == BandState::Hunting)
                ids.push_back(id);
        for (uint32 id : ids)
            if (Band* b = FindBand(id))
                if (b->state == BandState::Hunting)
                {
                    HuntTick(*b);
                    // Hunter band whose hunt ended (any way but "called off"): roam elsewhere or dissolve.
                    if (Band* d = FindBand(id);
                        d && !d->forPlayer.IsEmpty() && d->state != BandState::Hunting && (d->afterHunt || !d->finish.empty()))
                        AfterHunt(id);
                    // Decided player hunt (defeat or win): the band is done, its members go their own way.
                    else if (Band* d = FindBand(id); d && !d->finish.empty() && cfg.dissolveOnOutcome)
                        Dissolve(id, d->finish, false);
                    else if (d)
                        d->finish.clear();
                }
    }

    // ------------------------------------------------------------------------------------------------ helpers for commands
    Band* NearestBand(Player* ref, bool enemyOnly)
    {
        Band* best = nullptr;
        float bd = 1e9f;
        for (auto& [id, b] : g_bands)
        {
            if (enemyOnly && b.team == ref->GetTeamId())
                continue;
            Player* l = ObjectAccessor::FindPlayer(b.leader);
            if (!l || !l->IsInWorld() || l->GetMapId() != ref->GetMapId())
                continue;
            float d = ref->GetExactDist(l);
            if (d < bd)
            {
                bd = d;
                best = &b;
            }
        }
        return best;
    }
}

// Gate duels raise random bots to the real player's level band the same way (tier 0: the bot's own gear ceiling).
std::string BotTactics::RaiseRandomBot(Player* p, uint8 level)
{
    return EmpowerMember(p, level, 0);
}

bool BotTactics::IsWarbandMember(ObjectGuid guid)
{
    std::lock_guard<std::mutex> lock(g_activeLock);
    return g_activeSet.count(guid.GetRawValue()) != 0;
}

// ---------------------------------------------------------------------------------------------------- BtTeam store
// Written by the coordinator (world thread), read by bt pvp on map threads: one immutable snapshot per band,
// swapped under the mutex; readers keep their shared_ptr while they use it. The same mutex guards the damage /
// heal observations the UnitScript below records from the map threads.
namespace BtTeam
{
    namespace
    {
        // Exponentially decayed accumulator (value halves every halfLifeMs).
        struct Decay
        {
            float v = 0.0f;
            uint64 ms = 0;

            float At(uint64 now, float halfLifeMs) const
            {
                return now <= ms ? v : v * std::exp2(-float(now - ms) / halfLifeMs);
            }
            void Add(float x, uint64 now, float halfLifeMs)
            {
                v = At(now, halfLifeMs) + x;
                ms = std::max(ms, now);
            }
        };
        constexpr float DAMAGE_HALF_LIFE_MS = 5000.0f;
        constexpr float HEAL_HALF_LIFE_MS = 10000.0f;

        std::mutex g_teamLock;
        std::unordered_map<uint32, std::shared_ptr<Info const>> g_teamByBand;
        std::unordered_map<uint64, uint32> g_teamByMember;
        std::atomic<uint32> g_teamCount{0};  // lock-free "no band engaged" fast path for every bot
        std::unordered_map<uint64, uint32> g_preyRefs;                          // prey guid -> plans listing it
        std::unordered_map<uint32, std::unordered_map<uint64, Decay>> g_damage;  // band -> attacker -> damage
        std::unordered_map<uint64, Decay> g_heals;                              // prey healer -> heal casts

        uint64 ObsNowMs() { return uint64(GameTime::GetGameTimeMS().count()); }

        void EraseMembersLocked(uint32 bandId)
        {
            for (auto it = g_teamByMember.begin(); it != g_teamByMember.end();)
                it = it->second == bandId ? g_teamByMember.erase(it) : std::next(it);
        }

        void PreyRefsLocked(std::shared_ptr<Info const> const& snap, int delta)
        {
            if (!snap)
                return;
            for (uint64 g : snap->prey)
            {
                if (delta > 0)
                {
                    ++g_preyRefs[g];
                    continue;
                }
                auto it = g_preyRefs.find(g);
                if (it != g_preyRefs.end() && --it->second == 0)
                {
                    g_preyRefs.erase(it);
                    g_heals.erase(g);
                }
            }
        }
    }

    std::shared_ptr<Info const> Get(Player* bot)
    {
        if (!bot || g_teamCount.load(std::memory_order_relaxed) == 0)
            return nullptr;
        uint64 me = bot->GetGUID().GetRawValue();
        std::lock_guard<std::mutex> lock(g_teamLock);
        auto m = g_teamByMember.find(me);
        if (m == g_teamByMember.end())
            return nullptr;
        auto b = g_teamByBand.find(m->second);
        return b == g_teamByBand.end() ? nullptr : b->second;
    }

    void Publish(Info info)
    {
        auto snap = std::make_shared<Info const>(std::move(info));
        std::shared_ptr<Info const> old;  // released outside the lock
        std::lock_guard<std::mutex> lock(g_teamLock);
        EraseMembersLocked(snap->bandId);
        for (uint64 m : snap->members)
            g_teamByMember[m] = snap->bandId;
        std::shared_ptr<Info const>& slot = g_teamByBand[snap->bandId];
        PreyRefsLocked(snap, +1);
        PreyRefsLocked(slot, -1);
        old = std::move(slot);
        slot = std::move(snap);
        g_teamCount.store(uint32(g_teamByBand.size()), std::memory_order_relaxed);
    }

    void Withdraw(uint32 bandId)
    {
        std::shared_ptr<Info const> old;
        std::lock_guard<std::mutex> lock(g_teamLock);
        auto it = g_teamByBand.find(bandId);
        if (it == g_teamByBand.end())
            return;
        PreyRefsLocked(it->second, -1);
        old = std::move(it->second);
        g_teamByBand.erase(it);
        EraseMembersLocked(bandId);
        g_damage.erase(bandId);
        g_teamCount.store(uint32(g_teamByBand.size()), std::memory_order_relaxed);
    }

    float RecentDamage(uint32 bandId, uint64 attacker)
    {
        std::lock_guard<std::mutex> lock(g_teamLock);
        auto b = g_damage.find(bandId);
        if (b == g_damage.end())
            return 0.0f;
        auto a = b->second.find(attacker);
        return a == b->second.end() ? 0.0f : a->second.At(ObsNowMs(), DAMAGE_HALF_LIFE_MS);
    }

    float RecentHeals(uint64 healer)
    {
        std::lock_guard<std::mutex> lock(g_teamLock);
        auto h = g_heals.find(healer);
        return h == g_heals.end() ? 0.0f : h->second.At(ObsNowMs(), HEAL_HALF_LIFE_MS);
    }

    // Map threads (UnitScript): both units are on the calling map. Cheap exits before the lock: no band engaged, or
    // not player vs player.
    void RecordDamage(Unit* attacker, Unit* victim, uint32 damage)
    {
        if (g_teamCount.load(std::memory_order_relaxed) == 0 || !damage || !attacker || !victim ||
            victim->GetTypeId() != TYPEID_PLAYER)
            return;
        Player* a = attacker->GetCharmerOrOwnerPlayerOrPlayerItself();
        if (!a || a == victim)
            return;
        uint64 now = ObsNowMs();
        std::lock_guard<std::mutex> lock(g_teamLock);
        auto m = g_teamByMember.find(victim->GetGUID().GetRawValue());
        if (m == g_teamByMember.end() || !g_preyRefs.count(a->GetGUID().GetRawValue()))
            return;
        g_damage[m->second][a->GetGUID().GetRawValue()].Add(float(damage), now, DAMAGE_HALF_LIFE_MS);
    }

    // A heal cast by a prey player on another player. Mana-free heals (procs: Vampiric Embrace, Judgement of Light,
    // Earth Shield charges ...) are ignored: they do not show a healer.
    void RecordHeal(Unit* healer, Unit* target, SpellInfo const* spell)
    {
        if (g_teamCount.load(std::memory_order_relaxed) == 0 || !healer || !target || healer == target ||
            healer->GetTypeId() != TYPEID_PLAYER || target->GetTypeId() != TYPEID_PLAYER)
            return;
        if (spell && !spell->ManaCost && !spell->ManaCostPercentage)
            return;
        uint64 now = ObsNowMs();
        std::lock_guard<std::mutex> lock(g_teamLock);
        uint64 raw = healer->GetGUID().GetRawValue();
        if (!g_preyRefs.count(raw))
            return;
        g_heals[raw].Add(1.0f, now, HEAL_HALF_LIFE_MS);
    }
}

// Map threads: observations for the war-band coordinator (BtTeam::RecordDamage / RecordHeal).
class BotTacticsWarbandObserver : public UnitScript
{
public:
    BotTacticsWarbandObserver()
        : UnitScript("BotTacticsWarbandObserver", true, {UNITHOOK_ON_DAMAGE, UNITHOOK_MODIFY_HEAL_RECEIVED})
    {
    }

    void OnDamage(Unit* attacker, Unit* victim, uint32& damage) override
    {
        BtTeam::RecordDamage(attacker, victim, damage);
        RecordPvpContact(attacker, victim);  // also fully absorbed hits: the fight is on
    }

    // Unit::HealBySpell calls this as (caster, heal target, ...), whatever the parameter names say.
    void ModifyHealReceived(Unit* caster, Unit* target, uint32& heal, SpellInfo const* spellInfo) override
    {
        if (heal)
            BtTeam::RecordHeal(caster, target, spellInfo);
    }
};

class BotTacticsWarbandWorld : public WorldScript
{
public:
    BotTacticsWarbandWorld()
        : WorldScript("BotTacticsWarbandWorld", {WORLDHOOK_ON_UPDATE, WORLDHOOK_ON_AFTER_CONFIG_LOAD, WORLDHOOK_ON_SHUTDOWN})
    {
    }

    void OnAfterConfigLoad(bool /*reload*/) override { LoadConfig(); }

    void OnShutdown() override
    {
        if (!g_bands.empty())
            DissolveAll("server shutdown");
    }

    void OnUpdate(uint32 diff) override
    {
        g_now += diff;
        if (!g_loaded)
            LoadConfig();
        if (!PlayerbotAI::forceActiveHook)
        {
            PlayerbotAI::forceActiveHook = &ForceActiveHook;
            PlayerbotAI::keepLevelHook = &ForceActiveHook;  // level brackets leave band members alone
            ai::pvp::safehub::SetTargetVeto(&TargetVetoHook);
        }
        if (!g_notoLoaded && cfg.notoEnable)
            LoadNotoriety();
        g_safeHubWanted.store(g_enabled && cfg.safeHubEnable && !g_bands.empty(), std::memory_order_relaxed);
        g_contactWanted.store(g_enabled && !g_bands.empty(), std::memory_order_relaxed);
        if (!g_enabled)
        {
            if (!g_bands.empty())
                DissolveAll("feature off");
            return;
        }
        if (!g_empowerQueue.empty())
            ProcessEmpowerQueue();
        _fastMs += diff;
        _sweepMs += diff;
        if (_fastMs >= FAST_TICK_MS)
        {
            _fastMs = 0;
            FastTick();
        }
        if (_sweepMs >= cfg.sweepMs)
        {
            _sweepMs = 0;
            Sweep();
        }
    }

private:
    uint32 _fastMs = 0;
    uint32 _sweepMs = 0;
};

// Map thread of each player: keeps the safe-hub cache of the real players fresh (the search itself runs at most
// once per SafeHub.CacheSec per player) for the world-thread coordinator. Bots are skipped.
class BotTacticsSafeHubPlayer : public PlayerScript
{
public:
    BotTacticsSafeHubPlayer() : PlayerScript("BotTacticsSafeHubPlayer", {PLAYERHOOK_ON_UPDATE}) {}

    void OnPlayerUpdate(Player* player, uint32 /*diff*/) override
    {
        if (!g_safeHubWanted.load(std::memory_order_relaxed) || !player || !player->IsInWorld() ||
            !IsRealPlayer(player))
            return;
        ai::pvp::safehub::IsInSafeHub(player, player);
    }
};

class BotTacticsWarbandCommand : public CommandScript
{
public:
    BotTacticsWarbandCommand() : CommandScript("BotTacticsWarbandCommand") {}

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable wbTable = {
            {"status", HandleStatus, SEC_GAMEMASTER, Console::Yes},
            {"on", HandleOn, SEC_GAMEMASTER, Console::Yes},
            {"off", HandleOff, SEC_GAMEMASTER, Console::Yes},
            {"form", HandleForm, SEC_GAMEMASTER, Console::No},
            {"hunt", HandleHunt, SEC_GAMEMASTER, Console::No},
            {"disband", HandleDisband, SEC_GAMEMASTER, Console::Yes},
            {"notoriety", HandleNotoriety, SEC_GAMEMASTER, Console::Yes},
        };
        static ChatCommandTable root = {
            {"warband", wbTable},
        };
        return root;
    }

    static bool HandleStatus(ChatHandler* handler)
    {
        handler->SendSysMessage(Acore::StringFormat(
            "|cff66ccffWar-bands:|r {} | {} bands, {}/{} bots | formed {} hunts {} kills {}",
            g_enabled ? "ON" : "OFF", uint32(g_bands.size()), TotalMembers(), cfg.maxBots, g_formedTotal, g_huntsTotal,
            g_killsTotal));
        Player* me = handler->IsConsole() ? nullptr : handler->GetPlayer();
        for (auto const& [id, b] : g_bands)
        {
            uint32 lo, hi;
            LevelSpan(b, lo, hi);
            uint32 alive = 0;
            for (ObjectGuid const& g : b.members)
                if (Player* p = ObjectAccessor::FindPlayer(g))
                    alive += p->IsAlive() ? 1 : 0;
            Player* l = ObjectAccessor::FindPlayer(b.leader);
            std::string target = "-";
            if (!b.targetPlayer.IsEmpty())
            {
                Player* t = ObjectAccessor::FindPlayer(b.targetPlayer);
                target = t ? Acore::StringFormat("{} ({:.0f} yd{})", t->GetName(), l ? l->GetExactDist(t) : -1.0f,
                                                 b.engaged ? ", engaged" : "")
                           : "?";
            }
            else if (b.targetBand)
                target = Acore::StringFormat("band #{}{}", b.targetBand, b.engaged ? " (engaged)" : "");
            if (b.engaged && !b.focus.IsEmpty())
                target += Acore::StringFormat(" focus {}{}", NameOf(b.focus),
                                              b.ccTarget.IsEmpty() ? "" : ", cc " + NameOf(b.ccTarget));
            std::string where = l && me && l->GetMapId() == me->GetMapId()
                                    ? Acore::StringFormat(", {:.0f} yd from you", me->GetExactDist(l))
                                    : "";
            uint64 left = b.dieAtMs > g_now ? (b.dieAtMs - g_now) / MINUTE / IN_MILLISECONDS : 0;
            handler->SendSysMessage(Acore::StringFormat(
                "#{} {} | {} | {} alive/{} | lvl {}-{} | {} | target {} | leader {}{} | {} min left", id, TeamName(b.team),
                ZoneName(b.zoneId), alive, uint32(b.members.size()), lo, hi, b.postHunt ? (b.relocating ? "leaving after its hunt" : "roaming after its hunt") : StateName(b.state),
                target == "-" && !b.forPlayer.IsEmpty() ? "for " + NameOf(b.forPlayer) : target,
                l ? l->GetName() : "?", where, uint32(left)));
        }

        // Notoriety of the online real players.
        if (!cfg.notoEnable)
        {
            handler->SendSysMessage("Notoriety: off (BotTactics.Warband.Notoriety.Enable = 0).");
            return true;
        }
        if (!g_notoLoaded)
            LoadNotoriety();
        std::string list;
        uint32 count = 0;
        for (auto const& [guid, p] : ObjectAccessor::GetPlayers())
        {
            if (!p || !p->IsInWorld() || !IsRealPlayer(p))
                continue;
            auto it = g_noto.find(p->GetGUID().GetCounter());
            NotorietyEntry e = it == g_noto.end() ? NotorietyEntry() : it->second;
            uint32 tier = std::min(e.tier, cfg.notoMaxTier);
            if (!list.empty())
                list += ", ";
            list += Acore::StringFormat("{} (lvl {}) T{} s{}/d{}", p->GetName(), p->GetLevel(), tier, e.survived, e.deaths);
            ++count;
        }
        handler->SendSysMessage(Acore::StringFormat("|cff66ccffNotoriety|r (max {}, +{} lvl/tier up to +{}, +{} ilvl/tier), "
                                                    "{} online player(s): {}",
                                                    cfg.notoMaxTier, cfg.levelPerTier, cfg.maxLevelBonus,
                                                    cfg.ilvlPerTier, count, list.empty() ? "-" : list));
        if (!g_empowerQueue.empty())
            handler->SendSysMessage(Acore::StringFormat("Empowerment queue: {} member(s).", uint32(g_empowerQueue.size())));
        return true;
    }

    // .warband notoriety [name] [set N|reset]  (no name: selected player or yourself)
    static bool HandleNotoriety(ChatHandler* handler, Tail args)
    {
        std::vector<std::string> tok;
        {
            std::string cur;
            for (char c : std::string(args))
            {
                if (c == ' ' || c == '\t')
                {
                    if (!cur.empty())
                        tok.push_back(cur);
                    cur.clear();
                }
                else
                    cur.push_back(c);
            }
            if (!cur.empty())
                tok.push_back(cur);
        }
        size_t i = 0;
        std::string name;
        if (i < tok.size() && tok[i] != "set" && tok[i] != "reset")
            name = tok[i++];

        ObjectGuid guid;
        if (!name.empty())
        {
            if (!normalizePlayerName(name))
            {
                handler->SendSysMessage("Invalid name.");
                return true;
            }
            guid = sCharacterCache->GetCharacterGuidByName(name);
        }
        else if (!handler->IsConsole())
        {
            if (Player* sel = handler->getSelectedPlayerOrSelf())
            {
                guid = sel->GetGUID();
                name = sel->GetName();
            }
        }
        if (guid.IsEmpty())
        {
            handler->SendSysMessage("Usage: .warband notoriety [name] [set N|reset] - player not found.");
            return true;
        }

        if (!g_notoLoaded)
            LoadNotoriety();
        if (i < tok.size())
        {
            std::string action = tok[i++];
            NotorietyEntry& e = NotoEntry(guid);
            uint32 old = e.tier;
            if (action == "reset")
                e = NotorietyEntry();
            else if (action == "set" && i < tok.size())
                e.tier = std::min<uint32>(uint32(std::strtoul(tok[i].c_str(), nullptr, 10)), cfg.notoMaxTier);
            else
            {
                handler->SendSysMessage("Usage: .warband notoriety [name] [set N|reset]");
                return true;
            }
            SaveNotoriety(guid.GetCounter(), e);
            std::string by = handler->IsConsole() ? "console" : handler->GetPlayer()->GetName();
            LOG_INFO("module", "[Warband] notoriety {} {} by {}: tier {} -> {}", name, action, by, old, e.tier);
        }

        auto it = g_noto.find(guid.GetCounter());
        NotorietyEntry e = it == g_noto.end() ? NotorietyEntry() : it->second;
        uint32 tier = std::min(e.tier, cfg.notoMaxTier);
        handler->SendSysMessage(Acore::StringFormat(
            "{}: notoriety {}/{} (survived {}, died {}) - next band: +{} level(s) over him, ilvl ceiling +{}{}", name,
            tier, cfg.notoMaxTier, e.survived, e.deaths, TierLevelBonus(tier), tier * cfg.ilvlPerTier,
            cfg.notoEnable ? "" : " (notoriety is OFF)"));
        return true;
    }

    static bool HandleOn(ChatHandler* handler)
    {
        g_enabled = true;
        LOG_INFO("module", "[Warband] switched on by command");
        handler->SendSysMessage("War-bands ON.");
        return true;
    }

    static bool HandleOff(ChatHandler* handler)
    {
        g_enabled = false;
        DissolveAll("switched off by command");
        LOG_INFO("module", "[Warband] switched off by command");
        handler->SendSysMessage("War-bands OFF (all bands dissolved).");
        return true;
    }

    static bool HandleForm(ChatHandler* handler)
    {
        Player* gm = handler->GetPlayer();
        if (!gm)
            return false;
        if (!LocationAllowed(gm))
        {
            handler->SendSysMessage("Not here: city / sanctuary / instance / battleground / prohibited or blacklisted zone.");
            return true;
        }
        if (cfg.hunterFormation)
        {
            std::string fail;
            if (!FormHunterBand(gm, Acore::StringFormat("forced by {}", gm->GetName()), &fail))
            {
                handler->SendSysMessage("No band formed: " + fail + ".");
                return true;
            }
            Band& hb = g_bands.rbegin()->second;
            handler->SendSysMessage(Acore::StringFormat("Formed band #{} ({} members) for you, gathering {:.0f} yd away; "
                                                        "it hunts you once together.",
                                                        hb.id, uint32(hb.members.size()),
                                                        gm->GetExactDist(hb.gx, hb.gy, hb.gz)));
            return true;
        }
        TeamId team = gm->GetTeamId() == TEAM_ALLIANCE ? TEAM_HORDE : TEAM_ALLIANCE;
        uint32 lvl = gm->GetLevel();
        uint32 minLvl = std::max<uint32>(cfg.minLevel, lvl > cfg.levelRange ? lvl - cfg.levelRange : 1);
        uint32 maxLvl = lvl + cfg.levelRange;
        std::vector<Player*> cand = CollectCandidates(gm->GetMapId(), gm->GetZoneId(), team, minLvl, maxLvl);
        std::vector<Player*> seeds = cand;
        std::sort(seeds.begin(), seeds.end(),
                  [gm](Player* a, Player* b) { return gm->GetExactDist2d(a) < gm->GetExactDist2d(b); });
        if (!FormBand(cand, seeds, Acore::StringFormat("forced by {}", gm->GetName())))
        {
            handler->SendSysMessage(Acore::StringFormat(
                "No band formed: {} idle {} random bots of level {}-{} in this zone (need {} within {:.0f} yd of each "
                "other, MaxBots {}/{}).",
                uint32(cand.size()), TeamName(team), minLvl, maxLvl, MIN_BAND, cfg.gatherRadius, TotalMembers(),
                cfg.maxBots));
            return true;
        }
        Band& b = g_bands.rbegin()->second;
        b.state = BandState::Roaming;  // allow .warband hunt right away
        Player* l = ObjectAccessor::FindPlayer(b.leader);
        handler->SendSysMessage(Acore::StringFormat("Formed band #{} ({} {} bots), leader {} at {:.0f} yd.", b.id,
                                                    uint32(b.members.size()), TeamName(team), l ? l->GetName() : "?",
                                                    l ? gm->GetExactDist(l) : -1.0f));
        if (!g_enabled)
            handler->SendSysMessage("Note: war-bands are OFF (.warband on); the band will be dissolved on the next tick.");
        return true;
    }

    static bool HandleHunt(ChatHandler* handler)
    {
        Player* gm = handler->GetPlayer();
        if (!gm)
            return false;
        Band* b = NearestBand(gm, true);
        if (!b)
        {
            handler->SendSysMessage("No enemy band on this map (.warband form first).");
            return true;
        }
        Player* l = ObjectAccessor::FindPlayer(b->leader);
        if (!l)
            return true;
        if (b->state == BandState::Hunting)
            EndHunt(*b, "re-targeted by command", false, false);
        CommitPlayer(*b, l, gm, true);
        handler->SendSysMessage(Acore::StringFormat("Band #{} ({}) now hunts you, leader {} at {:.0f} yd.", b->id,
                                                    TeamName(b->team), l->GetName(), gm->GetExactDist(l)));
        if (gm->IsGameMaster())
            handler->SendSysMessage("Note: GM mode is on - bots cannot attack you (.gm off).");
        return true;
    }

    static bool HandleDisband(ChatHandler* handler, Optional<std::string> arg)
    {
        if ((arg && *arg == "all") || handler->IsConsole())
        {
            uint32 n = uint32(g_bands.size());
            DissolveAll("disbanded by command");
            handler->SendSysMessage(Acore::StringFormat("Dissolved {} band(s).", n));
            return true;
        }
        Player* gm = handler->GetPlayer();
        Band* b = gm ? NearestBand(gm, false) : nullptr;
        if (!b)
        {
            handler->SendSysMessage("No band on this map (use .warband disband all).");
            return true;
        }
        uint32 id = b->id;
        Dissolve(id, "disbanded by command", false);
        handler->SendSysMessage(Acore::StringFormat("Dissolved band #{}.", id));
        return true;
    }
};

void AddSC_bot_tactics_warbands()
{
    // PvpLoadout: band members want their PvP talent group (tick, world thread).
    PvpLoadout::WarbandMember() = [](ObjectGuid g) { return g_memberSet.count(g.GetRawValue()) > 0; };
    new BotTacticsWarbandWorld();
    new BotTacticsWarbandObserver();
    new BotTacticsSafeHubPlayer();
    new BotTacticsWarbandCommand();
}
