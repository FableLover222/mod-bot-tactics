/*
 * mod-bot-tactics - script loader (function name is derived from the module directory name).
 */

void AddSC_bot_tactics_bench();
void AddSC_bot_tactics_module();

void Addmod_bot_tacticsScripts()
{
    AddSC_bot_tactics_module();
    AddSC_bot_tactics_bench();
}
