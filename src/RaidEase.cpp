/*
 * mod-bot-tactics - raid ease (owner request 2026-11-23): raid mechanics hit much softer, boss health and melee stay.
 *
 * The owner raids with bots; the bots do not play every mechanic and "the mechanics still kill me". Instead of
 * scripting every boss, raid creature spells are made survivable everywhere at once:
 *   - SpellDamagePct: spell and periodic damage a raid creature (not a player-controlled unit) does to a player or a
 *     player's pet is cut to this percent (clouds, eruptions, breaths, explosions, add auras). Melee and boss health
 *     are untouched.
 *   - BlockKillers: in raid maps a creature cannot start a spell that instantly kills (SPELL_EFFECT_INSTAKILL on a
 *     non-self target), charms / possesses (mind control) or is a "Berserk" hard enrage.
 *   - MalygosSkip: Malygos dies when he drops to 50% instead of starting phase 2 (hover discs, then the drake phase).
 *     The instance's DONE handling still summons Alexstrasza and the loot.
 * Config (mod_bot_tactics.conf): BotTactics.RaidEase.Enable, .SpellDamagePct, .BlockKillers, .MalygosSkip.
 * Reloadable with .reload config.
 */

#include "Config.h"
#include "Creature.h"
#include "Log.h"
#include "Map.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "Spell.h"
#include "SpellInfo.h"
#include "Unit.h"

namespace
{
    struct RaidEaseConfig
    {
        bool enable = false;
        uint32 spellDamagePct = 100;
        bool blockKillers = false;
        bool malygosSkip = false;
    };
    RaidEaseConfig g_Re;

    constexpr uint32 NPC_MALYGOS = 28859;

    void LoadRaidEaseConfig()
    {
        g_Re.enable = sConfigMgr->GetOption<bool>("BotTactics.RaidEase.Enable", false);
        g_Re.spellDamagePct = std::min<uint32>(100, sConfigMgr->GetOption<uint32>("BotTactics.RaidEase.SpellDamagePct", 20));
        g_Re.blockKillers = sConfigMgr->GetOption<bool>("BotTactics.RaidEase.BlockKillers", true);
        g_Re.malygosSkip = sConfigMgr->GetOption<bool>("BotTactics.RaidEase.MalygosSkip", true);
        LOG_INFO("server.loading", "[RaidEase] Enable={} SpellDamagePct={} BlockKillers={} MalygosSkip={}",
            g_Re.enable ? 1 : 0, g_Re.spellDamagePct, g_Re.blockKillers ? 1 : 0, g_Re.malygosSkip ? 1 : 0);
    }

    bool InRaid(Unit const* u)
    {
        Map* map = u ? u->GetMap() : nullptr;
        return map && map->IsRaid();
    }

    // A player, or a unit a player controls (pet, guardian, charmed).
    bool IsPlayerSide(Unit const* u) { return u && (u->IsPlayer() || u->IsControlledByPlayer()); }

    // Damage that comes from the raid's side: a creature not controlled by a player, or no caster any more
    // (a periodic aura whose caster despawned, e.g. a cloud).
    bool IsRaidSource(Unit const* attacker) { return !attacker || !IsPlayerSide(attacker); }

    void Scale(Unit* target, Unit* attacker, uint32& damage)
    {
        if (!g_Re.enable || g_Re.spellDamagePct >= 100 || !damage || !IsPlayerSide(target) || !InRaid(target) ||
            !IsRaidSource(attacker))
            return;
        damage = std::max<uint32>(1, damage * g_Re.spellDamagePct / 100);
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
}

class RaidEaseUnitScript : public UnitScript
{
public:
    RaidEaseUnitScript() : UnitScript("bot_tactics_raid_ease_unit") {}

    void ModifySpellDamageTaken(Unit* target, Unit* attacker, int32& damage, SpellInfo const* /*spellInfo*/) override
    {
        if (damage <= 0)
            return;
        uint32 d = uint32(damage);
        Scale(target, attacker, d);
        damage = int32(d);
    }

    void ModifyPeriodicDamageAurasTick(Unit* target, Unit* attacker, uint32& damage, SpellInfo const* /*spellInfo*/) override
    {
        Scale(target, attacker, damage);
    }

    // Runs before the boss AI's DamageTaken: the hit that takes Malygos to 50% kills him, so phase 2 never starts.
    uint32 DealDamage(Unit* /*attacker*/, Unit* victim, uint32 damage, DamageEffectType /*damagetype*/) override
    {
        if (!g_Re.enable || !g_Re.malygosSkip || !victim || !victim->IsCreature() || victim->GetEntry() != NPC_MALYGOS)
            return damage;
        uint32 const health = victim->GetHealth();
        uint32 const half = uint32(victim->CountPctFromMaxHealth(50));
        if (health > damage && health - damage <= half)
            return health;
        return damage;
    }
};

class RaidEaseSpellScript : public AllSpellScript
{
public:
    RaidEaseSpellScript() : AllSpellScript("bot_tactics_raid_ease_spell", { ALLSPELLHOOK_CAN_PREPARE }) {}

    bool CanPrepare(Spell* spell, SpellCastTargets const* targets, AuraEffect const* /*triggeredByAura*/) override
    {
        if (!g_Re.enable || !g_Re.blockKillers || !spell)
            return true;
        Unit* caster = spell->GetCaster() ? spell->GetCaster()->ToUnit() : nullptr;
        if (!caster || !caster->IsCreature() || IsPlayerSide(caster) || !InRaid(caster))
            return true;
        if (!IsKiller(spell->GetSpellInfo(), targets ? targets->GetUnitTarget() : nullptr))
            return true;
        LOG_DEBUG("module", "[RaidEase] blocked {} ({}) from {}", spell->GetSpellInfo()->Id,
            spell->GetSpellInfo()->SpellName[0], caster->GetName());
        return false;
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
    new RaidEaseWorldScript();
}
