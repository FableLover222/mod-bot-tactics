/*
 * mod-bot-tactics - fight recorder for the arena bench (implementation: FightRecorderImpl.h, compiled inside
 * PvpTelemetry.cpp so no CMake re-configure is needed).
 *
 * Also (BotTactics.Recorder.RealPlayer = 1): every PvP fight of a real player (duels, arena, battleground, world PvP) is
 * recorded in lanes 8-15 (kind pduel / parena / pdyn, see FightRecorderImpl.h) - no Recorder.Enable needed.
 *
 * While BotTactics.Recorder.Enable = 1 (live switch ".bench record on|off|status") every arena bench match is
 * written to <LogsDir>/replays/<match-id>.jsonl:
 *   line 1        header  {"hdr":1, match, map, comp, units, center, obstacles (2 yd cells), interrupt ranges, ...}
 *   every 200 ms  one sample line per participant (bots and their pets): position, facing, hp/power, target,
 *                 cast, movement direction, auto-attack / auto-shot, distance + LOS to target, LOS to own healer,
 *                 hard CC / root / silence, speed rate, immunities, defensives up, interrupt readiness, and the
 *                 bot's last executed playerbots action + trigger (when it changed)
 *   events        cast start / success / cancel-interrupt, CC aura applied / removed, breakable CC broken by own
 *                 team, death, scenario marks
 *   last line     {"end":1, result, dur}
 * Lines are built in a per-lane buffer (lane mutex) and written by one background writer thread.
 *
 * Threading: MatchStart / MatchEnd / Discard / Mark and the sampling tick run on the world thread (never concurrent
 * with map updates); spell / aura / damage hooks run on map threads and lock the lane's mutex.
 */

#ifndef MOD_BOT_TACTICS_FIGHT_RECORDER_H
#define MOD_BOT_TACTICS_FIGHT_RECORDER_H

#include "Define.h"
#include "ObjectGuid.h"

#include <string>
#include <vector>

class ChatHandler;
class Map;

namespace FightRecorder
{
    struct UnitDesc
    {
        ObjectGuid guid;
        std::string id;   // "A1", "B2" (pets get "<owner>p")
        std::string spec; // "hunter:1"
        uint8 cls = 0;
        uint8 tab = 0;
        char side = 'A';
    };

    bool Enabled();

    // Starts recording `lane` (0-7). center = arena centre (midpoint of the start positions). extraHeader = extra
    // JSON members for the header without braces, e.g. "\"scenario\":\"x\"". Returns the file path, "" if off.
    std::string MatchStart(uint32 lane, std::string const& matchId, std::vector<UnitDesc> const& units, Map* map,
                           std::string const& mapKey, float cx, float cy, float cz, std::string const& extraHeader);

    // Scenario / bench marks: {"t":..,"e":"mk","n":name[,extra]}
    void Mark(uint32 lane, std::string const& name, std::string const& extra = "");

    // Footer line, closes the file. result: "A", "B", "draw", "timeout", "abort".
    void MatchEnd(uint32 lane, std::string const& result, uint64 durMs);

    // Drops the lane's open match (the partial file stays, with an "abort" footer).
    void Discard(uint32 lane);

    // Ground-height obstacle cells (2 yd grid, +-50 yd around the centre) of a map, cached per map id.
    std::vector<std::pair<float, float>> const& Obstacles(Map* map, float cx, float cy, float cz);

    // ".bench record on|off|status"
    bool HandleCommand(ChatHandler* handler, std::string const& args);
}

#endif
