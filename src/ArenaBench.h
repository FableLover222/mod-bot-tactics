/*
 * mod-bot-tactics - arena bench (".bench arena"), see ArenaBench.cpp.
 * The ".bench" command table lives in Bench.cpp and forwards "arena", "status" and "stop" here.
 * World thread only.
 */

#ifndef MOD_BOT_TACTICS_ARENA_BENCH_H
#define MOD_BOT_TACTICS_ARENA_BENCH_H

#include <string>

class ChatHandler;

namespace ArenaBench
{
    // True from a successful start until the bots are logged out (including the final cleanup).
    bool Running();

    // ".bench arena <2v2|3v3> <teamA> [vs] <teamB> [matches] [season] [pvpMask] [map] [lanes=N]"
    bool HandleCommand(ChatHandler* handler, std::string const& args);

    void Status(ChatHandler* handler);

    // Ends the running match of every lane (draw), takes the bots out of the arena, then logs them out.
    void Stop(ChatHandler* handler);
}

#endif
