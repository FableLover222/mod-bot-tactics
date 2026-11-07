/*
 * mod-bot-tactics - script loader (function name is derived from the module directory name).
 */

void AddSC_bot_tactics_bench();
void AddSC_bot_tactics_arena_bench();
void AddSC_bot_tactics_module();
void AddSC_bot_tactics_gate_duels();

void Addmod_bot_tacticsScripts()
{
    AddSC_bot_tactics_module();
    AddSC_bot_tactics_bench();
    AddSC_bot_tactics_arena_bench();
    AddSC_bot_tactics_gate_duels();
}