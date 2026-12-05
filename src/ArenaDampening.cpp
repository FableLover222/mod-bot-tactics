/*
 * ArenaDampening (owner 2026-12-02: "implement a system like in Pandaria - healing reduced after some time, about 3
 * minutes after the start, then 10% more every minute"). Not retail 3.3.5 (WotLK has no dampening); an owner rule.
 *
 * In every arena (2v2 / 3v3 / 5v5, rated or skirmish, live and benches) from BotTactics.Dampening.StartSecs after the
 * gates open, all spell healing received (direct heals and heal-over-time ticks: Unit::HealBySpell ->
 * ModifyHealReceived) is cut by StepPct, and by StepPct more every StepSecs after that, up to MaxPct. The players in
 * the arena get a system message at each step.
 */

#include "AllBattlegroundScript.h"
#include "Battleground.h"
#include "Chat.h"
#include "Config.h"
#include "Log.h"
#include "Map.h"
#include "Pet.h"
#include "Player.h"
#include "SpellAuraEffects.h"
#include "SpellAuras.h"
#include "ScriptMgr.h"
#include "StringFormat.h"
#include "UnitScript.h"
#include "WorldScript.h"

#include <mutex>
#include <unordered_map>

namespace
{
    struct DampCfg
    {
        bool enable = true;
        uint32 startMs = 180000;
        uint32 stepMs = 60000;
        uint32 stepPct = 10;
        uint32 maxPct = 100;
    };
    DampCfg g_cfg;

    struct DampState
    {
        uint32 elapsedMs = 0;  // since the gates opened
        uint32 pct = 0;
        uint32 auraTickMs = 0;
    };

    // (owner 2026-12-02: "I should get a debuff visible") the client only shows spells it knows, so the dampening is
    // shown as Mortal Wound 25646 (Spell.dbc: SPELL_AURA_MOD_HEALING_PCT -10 per stack, 10 stacks, not dispellable;
    // its tooltip reads "healing reduced by 10% x stacks"): stacks = pct / 10, refreshed every second to 70 s while in
    // the arena, so it runs out after leaving. Its own effect is zeroed; ModifyHealReceived does the cut.
    constexpr uint32 DAMP_AURA = 25646;

    void SetDampAura(Unit* u, uint32 stacks)
    {
        if (!u || !u->IsInWorld())
            return;
        Aura* a = u->GetAura(DAMP_AURA);
        if (!stacks || !u->IsAlive())
        {
            if (a && !stacks)
                u->RemoveAurasDueToSpell(DAMP_AURA);
            return;
        }
        if (!a)
            a = u->AddAura(DAMP_AURA, u);
        if (!a)
            return;
        if (a->GetStackAmount() != stacks)
            a->SetStackAmount(uint8(stacks));
        // display only: the core counts just the strongest negative healing-pct aura (Unit::SpellHealingBonusTaken
        // GetMaxNegativeAuraModifier), so as the carrier it would vanish under a Mortal Strike; the hook below cuts
        // the heal on top of everything instead
        if (AuraEffect* e = a->GetEffect(EFFECT_0))
            if (e->GetAmount() != 0)
                e->ChangeAmount(0);
        a->SetMaxDuration(70000);
        a->SetDuration(70000);
    }
    std::mutex g_mx;
    std::unordered_map<uint32, DampState> g_state;  // battleground instance id

    uint32 PctFor(uint32 elapsedMs)
    {
        if (!g_cfg.enable || elapsedMs < g_cfg.startMs || !g_cfg.stepMs)
            return 0;
        uint32 const steps = 1 + (elapsedMs - g_cfg.startMs) / g_cfg.stepMs;
        return std::min(g_cfg.maxPct, steps * g_cfg.stepPct);
    }

    class ArenaDampeningWorld : public WorldScript
    {
    public:
        ArenaDampeningWorld() : WorldScript("ArenaDampeningWorld", {WORLDHOOK_ON_AFTER_CONFIG_LOAD}) { }

        void OnAfterConfigLoad(bool /*reload*/) override
        {
            g_cfg.enable = sConfigMgr->GetOption<bool>("BotTactics.Dampening.Enable", false);
            g_cfg.startMs = sConfigMgr->GetOption<uint32>("BotTactics.Dampening.StartSecs", 180) * 1000;
            g_cfg.stepMs = sConfigMgr->GetOption<uint32>("BotTactics.Dampening.StepSecs", 60) * 1000;
            g_cfg.stepPct = sConfigMgr->GetOption<uint32>("BotTactics.Dampening.StepPct", 10);
            g_cfg.maxPct = std::min<uint32>(100, sConfigMgr->GetOption<uint32>("BotTactics.Dampening.MaxPct", 100));
            LOG_INFO("module", "[Dampening] enable={} start={}s step={}s +{}% max {}%", g_cfg.enable, g_cfg.startMs / 1000,
                     g_cfg.stepMs / 1000, g_cfg.stepPct, g_cfg.maxPct);
        }
    };

    class ArenaDampeningBg : public AllBattlegroundScript
    {
    public:
        ArenaDampeningBg() : AllBattlegroundScript("ArenaDampeningBg", {ALLBATTLEGROUNDHOOK_ON_BATTLEGROUND_UPDATE,
                                                                        ALLBATTLEGROUNDHOOK_ON_BATTLEGROUND_DESTROY}) { }

        void OnBattlegroundUpdate(Battleground* bg, uint32 diff) override
        {
            if (!bg || !bg->isArena() || bg->GetStatus() != STATUS_IN_PROGRESS)
                return;
            uint32 pct, old;
            bool auraTick = false;
            {
                std::lock_guard<std::mutex> l(g_mx);
                DampState& st = g_state[bg->GetInstanceID()];
                st.elapsedMs += diff;
                old = st.pct;
                pct = PctFor(st.elapsedMs);
                st.pct = pct;
                st.auraTickMs += diff;
                if (pct && (st.auraTickMs >= 1000 || pct != old))
                {
                    st.auraTickMs = 0;
                    auraTick = true;
                }
            }
            if (auraTick)
            {
                uint32 const stacks = std::min<uint32>(10, (pct + 9) / 10);
                for (auto const& [guid, p] : bg->GetPlayers())
                    if (p)
                    {
                        SetDampAura(p, stacks);
                        if (Pet* pet = p->GetPet())
                            SetDampAura(pet, stacks);
                    }
            }
            if (pct == old)
                return;
            std::string const msg = Acore::StringFormat("Dampening: healing received -{}%", pct);
            for (auto const& [guid, p] : bg->GetPlayers())
                if (p && p->GetSession())
                    ChatHandler(p->GetSession()).SendSysMessage(msg);
            LOG_INFO("module", "[Dampening] arena {} map {}: healing -{}%", bg->GetInstanceID(), bg->GetMapId(), pct);
        }

        void OnBattlegroundDestroy(Battleground* bg) override
        {
            if (!bg)
                return;
            std::lock_guard<std::mutex> l(g_mx);
            g_state.erase(bg->GetInstanceID());
        }
    };

    class ArenaDampeningUnit : public UnitScript
    {
    public:
        ArenaDampeningUnit() : UnitScript("ArenaDampeningUnit", true, {UNITHOOK_MODIFY_HEAL_RECEIVED}) { }

        void ModifyHealReceived(Unit* target, Unit* healer, uint32& heal, SpellInfo const* /*spellInfo*/) override
        {
            if (!heal || !g_cfg.enable)
                return;
            Unit* u = target ? target : healer;
            if (!u || !u->IsInWorld())
                return;
            Map* m = u->GetMap();
            if (!m || !m->IsBattleArena())
                return;
            Battleground* bg = static_cast<BattlegroundMap*>(m)->GetBG();
            if (!bg)
                return;
            uint32 pct = 0;
            {
                std::lock_guard<std::mutex> l(g_mx);
                auto it = g_state.find(bg->GetInstanceID());
                if (it != g_state.end())
                    pct = it->second.pct;
            }
            if (pct)
                heal = uint32(uint64(heal) * (100 - pct) / 100);
        }
    };
}

void AddSC_bot_tactics_arena_dampening()
{
    new ArenaDampeningWorld();
    new ArenaDampeningBg();
    new ArenaDampeningUnit();
}
