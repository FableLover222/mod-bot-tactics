/*
 * mod-bot-tactics - PvP behaviour telemetry for the duel and arena benches (PvpTelemetry.cpp).
 *
 * The benches call RunStart / MatchStart / MatchEnd / MatchDiscard / RunEnd from the world thread;
 * the telemetry hooks (map threads) only record bots that are in a started, not yet ended match.
 * Output next to the bench CSV: pvp_telemetry_<run>.csv (one row per bot per match),
 * pvp_telemetry_<run>_casts.csv (every cast) and pvp_telemetry_<run>_summary.txt (per class:spec).
 */

#ifndef MOD_BOT_TACTICS_PVP_TELEMETRY_H
#define MOD_BOT_TACTICS_PVP_TELEMETRY_H

#include "ObjectGuid.h"

#include <string>
#include <vector>

class ChatHandler;

namespace PvpTelemetry
{
    struct BotDesc
    {
        ObjectGuid guid;
        std::string spec; // "class:tab", e.g. "rogue:0" (summary key)
        char side = 'A';  // 'A' or 'B' (bots of the other side of the same lane are the enemies)
    };

    // Opens a session if telemetry is enabled. kind = "duel" / "arena"; the run id and the output
    // directory are derived from the bench CSV path (bench_<x>.csv -> pvp_telemetry_<x>.*).
    void RunStart(char const* kind, std::string const& benchCsvPath);

    // A match of `lane` starts now (fight begins). Replaces anything still open on that lane.
    void MatchStart(uint32 lane, std::vector<BotDesc> const& bots);

    // The lane's match ended: writes one row per bot and folds it into the summary. No-op if the
    // lane has no started match. result: "A", "B", "draw", "timeout", "abort", ...
    void MatchEnd(uint32 lane, uint32 match, std::string const& result);

    // Drops the lane's match without writing it (lane aborted, bench stopped).
    void MatchDiscard(uint32 lane);

    // Closes the session: discards open matches, writes the summary file.
    void RunEnd(std::string const& why);

    // ".bench telemetry on|off|status"
    bool HandleCommand(ChatHandler* handler, std::string const& args);
}

#endif
