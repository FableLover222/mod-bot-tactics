/*
 * mod-bot-tactics - battleground bench (".bench bg"), see BgBench.cpp.
 * The ".bench" command table lives in Bench.cpp and forwards "bg", "status" and "stop" here. World thread only.
 */

#ifndef MOD_BOT_TACTICS_BG_BENCH_H
#define MOD_BOT_TACTICS_BG_BENCH_H

#include <string>

class ChatHandler;

namespace BgBench
{
    bool Running();

    // ".bench bg <wsg|ab|eots> <N per side> <matches> [pA=..] [pB=..] [sideA=..] [sideB=..] [season=N] [mask=N]
    //  [comp=class:tab,...] [timeout=secs]"
    bool HandleCommand(ChatHandler* handler, std::string const& args);

    void Status(ChatHandler* handler);
    void Stop(ChatHandler* handler);
}

#endif
