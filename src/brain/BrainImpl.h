/*
 * mod-bot-tactics - PvP brain, implementation (see Brain.h and the layout note in Core.h). Included once, at the
 * end of BotTacticsModule.cpp.
 */

#include "brain/Core.h"
#include "brain/ClassData.h"
#include "brain/RoleRanged.h"
#include "brain/RoleHealer.h"
#include "brain/RoleMelee.h"
#include "brain/SpecHunterMM.h"
#include "brain/SpecPriestDisc.h"
#include "brain/SpecWarriorArms.h"
#include "brain/SpecDkUnholy.h"
#include "brain/SpecPaladinRet.h"

namespace BrainImpl
{
    // ------------------------------------------------------------------------------------------------
    // spec registry: class + talent tab -> role executor. stage 2 = melee specs (override 2 / Brain.Melee).
    // ------------------------------------------------------------------------------------------------
    enum class Role : uint8
    {
        Ranged,
        Healer,
        Melee
    };

    struct SpecDef
    {
        uint8 cls;
        uint8 tab;
        Role role;
        uint8 stage;
        RangedSpec const* ranged;
        HealerSpec const* healer;
        MeleeSpec const* melee;
    };

    SpecDef const SPECS[] = {
        {CLASS_HUNTER, 1, Role::Ranged, 1, &SPEC_HUNTER_MM, nullptr, nullptr},
        {CLASS_PRIEST, 0, Role::Healer, 1, nullptr, &SPEC_PRIEST_DISC, nullptr},
        {CLASS_WARRIOR, 0, Role::Melee, 2, nullptr, nullptr, &SPEC_WARRIOR_ARMS},
        {CLASS_DEATH_KNIGHT, 2, Role::Melee, 2, nullptr, nullptr, &SPEC_DK_UNHOLY},
        {CLASS_PALADIN, 2, Role::Melee, 2, nullptr, nullptr, &SPEC_PALADIN_RET},
    };

    SpecDef const* FindSpec(uint8 cls, uint8 tab)
    {
        for (SpecDef const& d : SPECS)
            if (d.cls == cls && d.tab == tab)
                return &d;
        return nullptr;
    }

    // Brain on for this bot and this spec stage? ov: bench override (-1 = follow config, 0 = off, 1 = stage 1
    // specs, 2 = all specs).
    bool StageOn(SpecDef const* d, int ov)
    {
        if (!d || ov == 0)
            return false;
        if (ov < 0)
            return g_enabled.load(std::memory_order_relaxed) &&
                   (d->stage < 2 || g_meleeEnabled.load(std::memory_order_relaxed));
        return d->stage < 2 || ov >= 2;
    }

    bool BrainDriven(Player* p)
    {
        PlayerbotAI* ai = GET_PLAYERBOT_AI(p);
        if (!ai || ai->IsLegacyPvp())
            return false;
        SpecDef const* d = FindSpec(p->getClass(), AiFactory::GetPlayerSpecTab(p));
        return StageOn(d, OverrideOf(p->GetGUID().GetRawValue()));
    }

    // ------------------------------------------------------------------------------------------------
    // entry
    // ------------------------------------------------------------------------------------------------
    bool Hook(Player* bot, PlayerbotAI* ai, uint32 elapsed)
    {
        Battleground* bg = bot->GetBattleground();
        if (!bg || !bg->isArena() || bg->GetStatus() != STATUS_IN_PROGRESS)
            return false;
        if (!bot->IsAlive() || bot->HasAura(27827))
            return false;
        uint64 raw = bot->GetGUID().GetRawValue();
        int ov = OverrideOf(raw);
        if (ov == 0 || (ov < 0 && !g_enabled.load(std::memory_order_relaxed)))
            return false;
        if (ai->IsLegacyPvp())
            return false;

        BotState& s = StateOf(bot);
        if (s.instance != bg->GetInstanceID())
        {
            uint8 cls = bot->getClass();
            s = BotState();
            s.instance = bg->GetInstanceID();
            s.cls = cls;
            s.tab = AiFactory::GetPlayerSpecTab(bot);
            s.accum = TICK_MS;
        }
        SpecDef const* def = FindSpec(s.cls, s.tab);
        if (!StageOn(def, ov))
            return false;
        s.accum += elapsed;
        if (s.accum < TICK_MS)
            return true;
        s.accum = 0;
        g_activeTicks.fetch_add(1, std::memory_order_relaxed);

        Ctx c;
        c.bot = bot;
        c.ai = ai;
        c.bg = bg;
        c.s = &s;
        c.now = getMSTime();
        TeamId team = bot->GetBgTeamId();
        c.co = &CoachOf(bg->GetInstanceID(), team);
        for (auto const& kv : bg->GetPlayers())
        {
            Player* p = kv.second;
            if (!p || !p->IsInWorld() || p->GetMap() != bot->GetMap() || !p->IsAlive() || p->HasAura(27827))
                continue;
            if (p->GetBgTeamId() == team)
            {
                c.allies.push_back(p);
                if (p != bot && !c.partner)
                    c.partner = p;
                if (IsHealerP(p))
                    c.healer = p;
            }
            else if (bot->CanSeeOrDetect(p))
            {
                c.enemies.push_back(p);
                Coach::Seen& sn = c.co->seen[p->GetGUID().GetRawValue()];
                sn.x = p->GetPositionX();
                sn.y = p->GetPositionY();
                sn.z = p->GetPositionZ();
                sn.ms = c.now;
            }
            else
            {
                auto it = c.co->seen.find(p->GetGUID().GetRawValue());
                if (it != c.co->seen.end())
                    c.hidden.push_back({p, it->second.x, it->second.y, it->second.z, c.now - it->second.ms});
            }
        }

        UpdateCoach(c);
        ControlPets(c);

        if (Controlled(bot))
        {
            SetState(c, St::Controlled);
            // melee: Berserker Rage breaks a fear it is usable in
            if (def->melee && def->melee->kit->antiFear && bot->HasAuraType(SPELL_AURA_MOD_FEAR) &&
                Cast(c, bot, def->melee->kit->antiFear, "anti-fear (break)", true))
                return true;
            BreakCc(c);
            return true;
        }
        if (s.st == St::Controlled)
            s.st = St::None;

        switch (def->role)
        {
            case Role::Ranged:
                RangedTick(c, *def->ranged);
                break;
            case Role::Healer:
                HealerTick(c, *def->healer);
                break;
            case Role::Melee:
                MeleeTick(c, *def->melee);
                break;
        }
        return true;
    }
}

namespace Brain
{
    void LoadConfig()
    {
        BrainImpl::g_enabled = sConfigMgr->GetOption<bool>("BotTactics.Brain.Enable", false);
        BrainImpl::g_meleeEnabled = sConfigMgr->GetOption<bool>("BotTactics.Brain.Melee", false);
    }

    void Install()
    {
        g_btBrainHook = &BrainImpl::Hook;
        LOG_INFO("module", "mod-bot-tactics: PvP brain hook installed (BotTactics.Brain.Enable = {}, Melee = {}).",
                 BrainImpl::g_enabled.load() ? 1 : 0, BrainImpl::g_meleeEnabled.load() ? 1 : 0);
    }

    bool Enabled() { return BrainImpl::g_enabled; }
    void SetEnabled(bool on) { BrainImpl::g_enabled = on; }

    void SetOverride(ObjectGuid guid, int state)
    {
        std::lock_guard<std::mutex> lock(BrainImpl::g_ovLock);
        if (state < 0)
            BrainImpl::g_overrides.erase(guid.GetRawValue());
        else
            BrainImpl::g_overrides[guid.GetRawValue()] = state;
    }

    void ClearOverrides()
    {
        std::lock_guard<std::mutex> lock(BrainImpl::g_ovLock);
        BrainImpl::g_overrides.clear();
    }

    std::string Status()
    {
        std::ostringstream o;
        size_t ov;
        {
            std::lock_guard<std::mutex> lock(BrainImpl::g_ovLock);
            ov = BrainImpl::g_overrides.size();
        }
        o << "brain " << (BrainImpl::g_enabled ? "on" : "off") << ", melee " << (BrainImpl::g_meleeEnabled ? "on" : "off")
          << ", overrides " << ov << ", active ticks " << BrainImpl::g_activeTicks.load();
        return o.str();
    }
}
