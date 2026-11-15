/*
 * mod-bot-tactics - Stage 1 PvP brain (implementation: brain/BrainImpl.h, compiled inside BotTacticsModule.cpp so
 * no CMake re-configure is needed).
 *
 * Playerbots stays the "body" (login, gear, talents, PvE). While a supported bot (MM hunter, Disc priest) is in a
 * running arena match and the brain is on for it, mod-playerbots' PlayerbotAI::UpdateAI calls the registered hook
 * (g_btBrainHook) and skips its own engine; the brain then acts through core primitives (Player::CastSpell,
 * MotionMaster, SetOrientation, auto-repeat Auto Shot). When the match ends (or for any other class/spec) the hook
 * returns false and playerbots runs as before.
 *
 *   world model : per-tick snapshot of allies / enemies, interrupt readiness (real cooldowns), CC / DR, LOS.
 *   team coach  : per arena team - kill target (sticky), "do not damage" set (our breakable CC), peel requests.
 *   executors   : per bot, explicit persistent states (Hunter: Ranged / Kite / MeleeContact / Peel / Defensive;
 *                 Disc: Heal / SelfSurvive / Reposition / LosBreak), plus shared primitives (face-then-cast in the
 *                 same tick, interrupt-aware cast gate, attack-mode owner for Auto Shot / melee).
 *
 * Switch: BotTactics.Brain.Enable (default 0); per-bot override from the arena bench (pvp mask 16 = side A,
 * 32 = side B). The executed brain action / state are written to PlayerbotAI::lastExecAction / lastExecTrigger,
 * so the fight recorder shows them in the replay decision fields.
 */

#ifndef MOD_BOT_TACTICS_BRAIN_H
#define MOD_BOT_TACTICS_BRAIN_H

#include "ObjectGuid.h"

#include <string>

class Player;

namespace Brain
{
    void LoadConfig();
    void Install();  // registers the playerbots hook (world thread, once)
    bool Enabled();
    void SetEnabled(bool on);
    // Bench override: 1 = brain on for this bot, 0 = off, -1 = follow BotTactics.Brain.Enable.
    void SetOverride(ObjectGuid guid, int state);
    void ClearOverrides();
    // Tunable numbers (brain/Params.h). Duel bench side 0 = A / 1 = B: its set = config numbers + `items`
    // ("key=value,key:value ..."); returns "" or the errors (then the set stays at the config numbers).
    std::string SetBenchParams(int side, std::string const& items);
    // Bench fighter -> side set (0 / 1), -1 = config numbers again (SetOverride(guid, -1) also clears it).
    void SetParamSide(ObjectGuid guid, int side);
    // Non-default numbers of a set (0 config, 1 side A, 2 side B), "defaults" when none.
    std::string ParamsReport(int set);
    std::string Status();
    // Stage 3a world model: every player spell cast (the seen-cast enemy cooldown tracker); a forget when the bench resets
    // a fighter's cooldowns
    void OnSpellCast(Player* p, uint32 spellId);
    void ForgetSeen(ObjectGuid guid);
    // Bench prep (opponent known): warlock pet by matchup - Succubus vs a melee, Felhunter otherwise; Demonology keeps
    // its Felguard (BotTactics.Brain.WarlockMatchupPet)
    void PrepMatchupPet(Player* bot, Player* opponent);
    // Arena team coordinator bits per bot (brain/Team.h): -1 = follow BotTactics.Brain.Team
    void SetTeam(ObjectGuid guid, int bits);
}

#endif
