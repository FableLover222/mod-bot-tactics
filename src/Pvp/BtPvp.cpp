/*
 * mod-bot-tactics - PvP layer implementation. See BtPvp.h for the behaviour summary.
 */

#include "BtPvp.h"
#include "BtTeam.h"

#include "Event.h"
#include "Item.h"
#include "ItemTemplate.h"
#include "Opcodes.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "Playerbots.h"
#include "SharedDefines.h"
#include "SpellAuraDefines.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "Unit.h"
#include "WorldPacket.h"
#include "WorldSession.h"
#include "Log.h"
#include "Battleground.h"
#include "ObjectAccessor.h"
#include "GameTime.h"
#include "Spell.h"
#include "PvpCastGate.h"
#include "PvpUtils.h"
#include "Value/ArenaCoordValues.h"

#include <algorithm>
#include <array>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{
    constexpr uint32 SPELL_PVP_TRINKET = 42292;
    constexpr uint32 SPELL_EVERY_MAN_FOR_HIMSELF = 59752;
    constexpr uint32 SPELL_WILL_OF_THE_FORSAKEN = 7744;

    static_assert(BtPvp::CLASS_SLOTS == MAX_CLASSES, "BtPvp::CLASS_SLOTS must match MAX_CLASSES");

    // Spell lists come from the config (BotTacticsModule.cpp LoadSettings) as an immutable snapshot.
    // Map threads copy the shared_ptr under the mutex (cheap, no parsing) and keep it for the whole
    // Execute, so the std::string storage behind the char const* we pass around stays alive even if
    // .reload config publishes a new snapshot meanwhile.
    using Names = std::vector<std::string>;

    std::mutex g_listsLock;
    std::shared_ptr<BtPvp::SpellLists const> g_lists;

    Names const& EmptyNames()
    {
        static Names const none;
        return none;
    }

    Names const& ClassList(std::array<Names, BtPvp::CLASS_SLOTS> const& lists, uint8 cls)
    {
        return cls < lists.size() ? lists[cls] : EmptyNames();
    }

    constexpr uint64 CONTROL_MECHANICS = (1ULL << MECHANIC_POLYMORPH) | (1ULL << MECHANIC_SAPPED) |
                                         (1ULL << MECHANIC_SLEEP) | (1ULL << MECHANIC_HORROR) |
                                         (1ULL << MECHANIC_KNOCKOUT) | (1ULL << MECHANIC_DISORIENTED) |
                                         (1ULL << MECHANIC_BANISH) | (1ULL << MECHANIC_FREEZE);

    uint32 SpellIdOf(PlayerbotAI* ai, char const* name)
    {
        return ai->GetAiObjectContext()->GetValue<uint32>("spell id", name)->Get();
    }

    // Core-tracked diminishing returns: allow full and half duration, skip quarter and immune.
    bool DrAllows(Unit* target, uint32 spellId)
    {
        SpellInfo const* info = sSpellMgr->GetSpellInfo(spellId);
        if (!info)
            return false;
        DiminishingGroup group = GetDiminishingReturnsGroupForSpell(info, false);
        if (group == DIMINISHING_NONE)
            return true;
        return target->GetDiminishing(group) <= DIMINISHING_LEVEL_2;
    }

    // DrAllows plus the shared PvP CC chain hold (mod-playerbots castgate::WastesHardControl): no hard control on top
    // of one (anyone's, the real player's too) that outlasts the chain lead, or beside a group member's control cast.
    bool CcAllowed(PlayerbotAI* ai, Unit* target, uint32 spellId)
    {
        if (!DrAllows(target, spellId))
            return false;
        Player* b = ai->GetBot();
        if (ai->IsLegacyPvp() || !ai::pvp::IsInPvpCombat(b))
            return true;
        return !ai::pvp::castgate::WastesHardControl(b, target, sSpellMgr->GetSpellInfo(spellId));
    }

    char const* PickSpell(PlayerbotAI* ai, Names const& list, Unit* target)
    {
        for (std::string const& entry : list)
        {
            char const* name = entry.c_str();
            uint32 id = SpellIdOf(ai, name);
            bool can = id && ai->CanCastSpell(name, target);
            bool dr = id && CcAllowed(ai, target, id);
            if (BtPvp::Get().debug)
            {
                Player* b = ai->GetBot();
                LOG_INFO("module", "[BT]   {} '{}': id={} known={} cd={} canCast={} drOk={} dist={:.1f}", b->GetName(),
                         name, id, id ? b->HasSpell(id) : false, id ? b->HasSpellCooldown(id) : false, can, dr,
                         b->GetDistance(target));
            }
            if (can && dr)
                return name;
        }
        return nullptr;
    }

    Item* FindPvpTrinket(Player* bot)
    {
        if (bot->HasSpellCooldown(SPELL_PVP_TRINKET))
            return nullptr;
        for (uint8 slot : {EQUIPMENT_SLOT_TRINKET1, EQUIPMENT_SLOT_TRINKET2})
        {
            Item* item = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
            if (!item)
                continue;
            for (uint8 i = 0; i < MAX_ITEM_PROTO_SPELLS; ++i)
            {
                _Spell const& s = item->GetTemplate()->Spells[i];
                if (s.SpellId == int32(SPELL_PVP_TRINKET) && s.SpellTrigger == ITEM_SPELLTRIGGER_ON_USE)
                    return item;
            }
        }
        return nullptr;
    }

    bool FearLike(Player* bot)
    {
        return bot->HasAuraType(SPELL_AURA_MOD_FEAR) || bot->HasAuraType(SPELL_AURA_MOD_CHARM) ||
               bot->HasAuraWithMechanic(1ULL << MECHANIC_SLEEP);
    }

    uint32 RacialBreak(Player* bot)
    {
        if (bot->HasSpell(SPELL_EVERY_MAN_FOR_HIMSELF) && !bot->HasSpellCooldown(SPELL_EVERY_MAN_FOR_HIMSELF))
            return SPELL_EVERY_MAN_FOR_HIMSELF;
        if (FearLike(bot) && bot->HasSpell(SPELL_WILL_OF_THE_FORSAKEN) &&
            !bot->HasSpellCooldown(SPELL_WILL_OF_THE_FORSAKEN))
            return SPELL_WILL_OF_THE_FORSAKEN;
        return 0;
    }

    // ---- Arena healer CC ("bt healer cc window" / "bt cc healer") ----------------------------------------
    constexpr uint64 HEALER_CC_CLAIM_MS = 2000;  // covers a 1.5 s cast plus missile flight (Death Coil, Scatter)
    constexpr float HEALER_CC_SCAN_RANGE = 40.0f;
    constexpr float AOE_KILL_MARGIN = 2.0f;       // yards kept between an AoE CC and the kill target
    constexpr float DEST_FALLBACK_RADIUS = 8.0f;  // ground-targeted CC without a radius in its own spell

    constexpr uint64 CC_MECHANICS = CONTROL_MECHANICS | (1ULL << MECHANIC_STUN) | (1ULL << MECHANIC_FEAR) |
                                    (1ULL << MECHANIC_SILENCE) | (1ULL << MECHANIC_CHARM);

    // Already locked out (any CC or a silence) or turtled: never re-CC it (would waste DR / break our own CC).
    bool HealerLockedOut(Unit* u)
    {
        return BtPvp::IsControlled(u) || u->HasAuraType(SPELL_AURA_MOD_SILENCE) ||
               u->HasAuraType(SPELL_AURA_MOD_PACIFY_SILENCE) || ArenaKillTargetValue::HasTurtleAura(u);
    }

    bool IsCcSpell(SpellInfo const* info)
    {
        if (!info)
            return false;
        if (info->GetAllEffectsMechanicMask() & CC_MECHANICS)
            return true;
        if (info->Mechanic && ((1ULL << info->Mechanic) & CC_MECHANICS))
            return true;
        for (SpellEffectInfo const& eff : info->GetEffects())
        {
            switch (eff.ApplyAuraName)
            {
                case SPELL_AURA_MOD_STUN:
                case SPELL_AURA_MOD_FEAR:
                case SPELL_AURA_MOD_CONFUSE:
                case SPELL_AURA_MOD_CHARM:
                case SPELL_AURA_MOD_SILENCE:
                case SPELL_AURA_MOD_PACIFY_SILENCE:
                    return true;
                default:
                    break;
            }
        }
        return false;
    }

    // Removed by any damage (Polymorph, Blind, Gouge, Repentance, Hex, Scatter Shot, ...) or a fear
    // (damage-capped in 3.3.5): pointless on a target with a DoT ticking.
    bool BreaksOnDamage(SpellInfo const* info)
    {
        if (info->AuraInterruptFlags & AURA_INTERRUPT_FLAG_TAKE_DAMAGE)
            return true;
        for (SpellEffectInfo const& eff : info->GetEffects())
            if (eff.ApplyAuraName == SPELL_AURA_MOD_FEAR)
                return true;
        return false;
    }

    bool HasDamageOverTime(Unit* u)
    {
        return u->HasAuraType(SPELL_AURA_PERIODIC_DAMAGE) || u->HasAuraType(SPELL_AURA_PERIODIC_DAMAGE_PERCENT) ||
               u->HasAuraType(SPELL_AURA_PERIODIC_LEECH);
    }

    // Range and AoE safety for one spell. Caster-centred AoE (Psychic Scream, Intimidating Shout's fear) needs
    // the healer inside its radius and the kill target outside it; target/ground-centred AoE (Freezing Arrow)
    // needs the kill target away from the healer. Single-target spells: healer within max range.
    bool GeometryOk(Player* bot, SpellInfo const* info, Unit* healer, Unit* kill)
    {
        bool groundTargeted = (info->Targets & TARGET_FLAG_DEST_LOCATION) != 0;
        float selfRadius = 0.0f;
        float targetRadius = groundTargeted ? DEST_FALLBACK_RADIUS : 0.0f;
        for (SpellEffectInfo const& eff : info->GetEffects())
        {
            if (!eff.IsEffect() || !eff.IsTargetingArea())
                continue;
            float r = eff.HasRadius() ? eff.CalcRadius(bot) : DEST_FALLBACK_RADIUS;
            SpellTargetReferenceTypes ref = eff.TargetA.GetReferenceType();
            bool casterCentred =
                ref == TARGET_REFERENCE_TYPE_CASTER || (ref == TARGET_REFERENCE_TYPE_SRC && !groundTargeted);
            if (casterCentred)
                selfRadius = std::max(selfRadius, r);
            else
                targetRadius = std::max(targetRadius, r);
        }
        float range = info->GetMaxRange(false, bot);
        if (!bot->IsWithinDist(healer, range > 0.0f ? range : selfRadius))
            return false;
        if (kill && selfRadius > 0.0f && bot->IsWithinDist(kill, selfRadius + AOE_KILL_MARGIN))
            return false;
        if (kill && targetRadius > 0.0f && healer->IsWithinDist(kill, targetRadius + AOE_KILL_MARGIN))
            return false;
        return true;
    }

    char const* PickHealerCc(PlayerbotAI* ai, Names const& list, Unit* healer, Unit* kill, bool verbose)
    {
        Player* b = ai->GetBot();
        bool dotted = HasDamageOverTime(healer);
        for (std::string const& entry : list)
        {
            char const* name = entry.c_str();
            uint32 id = SpellIdOf(ai, name);
            SpellInfo const* info = id ? sSpellMgr->GetSpellInfo(id) : nullptr;
            bool geo = info && GeometryOk(b, info, healer, kill);
            bool dmgOk = info && !(dotted && BreaksOnDamage(info));
            bool dr = info && CcAllowed(ai, healer, id);
            bool can = geo && dmgOk && dr && ai->CanCastSpell(name, healer);  // CanCastSpell last: it builds a Spell
            if (verbose)
                LOG_INFO("module", "[BT]   {} healer-cc '{}': id={} known={} cd={} geo={} dmgOk={} drOk={} canCast={} "
                         "dist={:.1f}", b->GetName(), name, id, id ? b->HasSpell(id) : false,
                         id ? b->HasSpellCooldown(id) : false, geo, dmgOk, dr, can, b->GetDistance(healer));
            if (can)
                return name;
        }
        return nullptr;
    }

    // One CC per healer at a time: a bot that casts claims the healer for HEALER_CC_CLAIM_MS, so teammates
    // do not stack a second CC on it while the first is still casting/in flight (the aura check takes over
    // once it lands). Map threads of different arenas share the table -> mutex.
    struct HealerClaim
    {
        uint64 by;
        uint64 untilMs;
    };
    std::mutex g_claimLock;
    std::unordered_map<uint64, HealerClaim> g_claims;

    uint64 NowMs() { return uint64(GameTime::GetGameTimeMS().count()); }

    bool ClaimActive(Unit* healer)
    {
        std::lock_guard<std::mutex> guard(g_claimLock);
        auto it = g_claims.find(healer->GetGUID().GetRawValue());
        return it != g_claims.end() && it->second.untilMs > NowMs();
    }

    void ClaimHealer(Unit* healer, Player* bot)
    {
        std::lock_guard<std::mutex> guard(g_claimLock);
        uint64 now = NowMs();
        if (g_claims.size() > 256)
            for (auto it = g_claims.begin(); it != g_claims.end();)
                it = it->second.untilMs <= now ? g_claims.erase(it) : std::next(it);
        g_claims[healer->GetGUID().GetRawValue()] = {bot->GetGUID().GetRawValue(), now + HEALER_CC_CLAIM_MS};
    }

    // Real players (or bots outside this action) currently casting a CC on the healer count as a claim too.
    bool TeammateCastingCcOn(Battleground* bg, Player* bot, Unit* healer)
    {
        for (auto const& [guid, p] : bg->GetPlayers())
        {
            if (!p || p == bot || p->GetBgTeamId() != bot->GetBgTeamId())
                continue;
            Spell* sp = p->GetCurrentSpell(CURRENT_GENERIC_SPELL);
            if (sp && sp->m_targets.GetUnitTargetGUID() == healer->GetGUID() && IsCcSpell(sp->GetSpellInfo()))
                return true;
        }
        return false;
    }

    // Closest live enemy healer-spec player within scan range and LoS that is not the kill target and not
    // already locked out.
    Player* FindCcHealer(Player* bot, Battleground* bg, Unit* kill)
    {
        Player* best = nullptr;
        float bestDist = HEALER_CC_SCAN_RANGE;
        for (auto const& [guid, p] : bg->GetPlayers())
        {
            if (!p || p == kill || !p->IsAlive() || p->GetBgTeamId() == bot->GetBgTeamId())
                continue;
            if (!ArenaKillTargetValue::IsHealerSpec(p) || !bot->IsValidAttackTarget(p))
                continue;
            float d = bot->GetDistance(p);
            if (d > bestDist || HealerLockedOut(p) || !bot->IsWithinLOSInMap(p))
                continue;
            best = p;
            bestDist = d;
        }
        return best;
    }

    Player* TeamUnit(Player* bot, uint64 raw)
    {
        return raw ? ObjectAccessor::GetPlayer(*bot, ObjectGuid(raw)) : nullptr;  // map-local lookup
    }

    // War-band (chain off): the off target (team.ccTarget), for the members the coordinator allowed to CC it.
    Player* BandHealerCcCandidate(Player* bot, BtPvp::Settings const& s, Unit*& kill)
    {
        std::shared_ptr<BtTeam::Info const> team = BtTeam::Get(bot);
        if (!team || !BtTeam::Contains(team->ccBots, bot->GetGUID().GetRawValue()))
            return nullptr;
        kill = TeamUnit(bot, team->focus);
        if (!kill || !kill->IsAlive() || (!team->ccAnyHp && kill->GetHealthPct() > std::max(s.healerCcPct, team->healerCcPct)))
            return nullptr;
        Player* healer = TeamUnit(bot, team->ccTarget);
        if (!healer || healer == kill || !healer->IsAlive() || !bot->IsValidAttackTarget(healer) ||
            bot->GetDistance(healer) > HEALER_CC_SCAN_RANGE || HealerLockedOut(healer) ||
            !bot->IsWithinLOSInMap(healer))
            return nullptr;
        if (ClaimActive(healer) || BtPvp::TeammateCastingCcOn(bot, healer))
            return nullptr;
        return healer;
    }

    // Shared precondition of trigger and action: returns the healer to CC (and the kill target), or nullptr.
    Player* HealerCcCandidate(PlayerbotAI* ai, Player* bot, Unit*& kill)
    {
        kill = nullptr;
        BtPvp::Settings const& s = BtPvp::Get();
        if (ArenaKillTargetValue::IsHealerSpec(bot))
            return nullptr;
        if (!bot->InArena())  // war-band: its own switches (Team.HealerCc / OffTargetCc), not the arena one
            return BandHealerCcCandidate(bot, s, kill);
        if (!s.healerCcEnable)
            return nullptr;
        Battleground* bg = bot->GetBattleground();
        if (!bg)
            return nullptr;
        kill = ai->GetAiObjectContext()->GetValue<Unit*>("arena kill target")->Get();
        if (!kill || !kill->IsAlive() || kill->GetHealthPct() > s.healerCcPct)
            return nullptr;
        Player* healer = FindCcHealer(bot, bg, kill);
        if (!healer || ClaimActive(healer) || TeammateCastingCcOn(bg, bot, healer))
            return nullptr;
        return healer;
    }
}

namespace BtPvp
{
    Settings& Get()
    {
        static Settings s;
        return s;
    }

    std::shared_ptr<SpellLists const> GetSpellLists()
    {
        std::lock_guard<std::mutex> guard(g_listsLock);
        return g_lists;
    }

    void SetSpellLists(std::shared_ptr<SpellLists const> lists)
    {
        std::shared_ptr<SpellLists const> old;
        {
            std::lock_guard<std::mutex> guard(g_listsLock);
            old = std::move(g_lists);
            g_lists = std::move(lists);
        }
        // 'old' is released here, outside the lock (freed now only if no reader still holds it).
    }

    bool IsControlled(Unit* u)
    {
        return u->HasAuraType(SPELL_AURA_MOD_STUN) || u->HasAuraType(SPELL_AURA_MOD_FEAR) ||
               u->HasAuraType(SPELL_AURA_MOD_CONFUSE) || u->HasAuraType(SPELL_AURA_MOD_CHARM) ||
               u->HasAuraWithMechanic(CONTROL_MECHANICS);
    }

    // Medallion (42292) or Every Man for Himself (59752) ready: a stun would be broken at once.
    bool EnemyCanBreakStun(Unit* enemy)
    {
        Player* p = enemy->ToPlayer();
        if (!p)
            return false;
        if (FindPvpTrinket(p))
            return true;
        return p->HasSpell(SPELL_EVERY_MAN_FOR_HIMSELF) && !p->HasSpellCooldown(SPELL_EVERY_MAN_FOR_HIMSELF);
    }

    Unit* EnemyPlayerTarget(Player* bot)
    {
        Unit* t = bot->GetVictim();
        if (!t || !t->IsPlayer() || !t->IsAlive() || !bot->IsValidAttackTarget(t))
            return nullptr;
        return t;
    }

    // Thin exports of the file-local helpers above ("::X" = the anonymous-namespace version).
    uint32 SpellIdOf(PlayerbotAI* ai, char const* name) { return ::SpellIdOf(ai, name); }
    bool DrAllows(Unit* target, uint32 spellId) { return ::DrAllows(target, spellId); }
    bool IsCcSpell(SpellInfo const* info) { return ::IsCcSpell(info); }
    bool BreaksOnDamage(SpellInfo const* info) { return info && ::BreaksOnDamage(info); }
    bool HasDamageOverTime(Unit* u) { return ::HasDamageOverTime(u); }
    bool GeometryOk(Player* bot, SpellInfo const* info, Unit* target, Unit* keepOut)
    {
        return ::GeometryOk(bot, info, target, keepOut);
    }

    bool TeammateCastingCcOn(Player* bot, Unit* target)
    {
        if (Battleground* bg = bot->GetBattleground())
            return ::TeammateCastingCcOn(bg, bot, target);
        // War-band: the other band members.
        std::shared_ptr<BtTeam::Info const> team = BtTeam::Get(bot);
        if (!team)
            return false;
        for (uint64 raw : team->members)
        {
            Player* p = raw != bot->GetGUID().GetRawValue() ? TeamUnit(bot, raw) : nullptr;
            if (!p)
                continue;
            Spell* sp = p->GetCurrentSpell(CURRENT_GENERIC_SPELL);
            if (sp && sp->m_targets.GetUnitTargetGUID() == target->GetGUID() && ::IsCcSpell(sp->GetSpellInfo()))
                return true;
        }
        return false;
    }

    // Default: never feed a stun into an instant break (bench v2: rogues/paladins lost damage doing it).
    bool StunStartAllowed(Player* bot, Unit* t)
    {
        if (Get().stunIntoBreak || !EnemyCanBreakStun(t))
            return true;
        std::shared_ptr<SpellLists const> lists = GetSpellLists();
        uint8 cls = bot->getClass();
        return lists && cls < lists->stunIntoBreakBelowPct.size() &&
               t->GetHealthPct() <= lists->stunIntoBreakBelowPct[cls];
    }
}

bool BtKillWindowTrigger::IsActive()
{
    BtPvp::Settings const& s = BtPvp::Get();
    if (!s.killWindowEnable)
        return false;
    // Arena / engaged war-band with chaining on: "bt cc chain" owns the kill-target stuns (team-timed).
    if (BtCcChain::ChainOn(bot))
        return false;
    Unit* t = BtPvp::EnemyPlayerTarget(bot);
    if (!t || t->GetHealthPct() > s.killWindowPct)
        return false;
    // Chain on: an already controlled target is fine, the action times the stun to land as the CC ends.
    if (!s.chainEnable && BtPvp::IsControlled(t))
        return false;
    return BtPvp::StunStartAllowed(bot, t);
}

bool BtPeelSelfTrigger::IsActive()
{
    BtPvp::Settings const& s = BtPvp::Get();
    if (!s.peelEnable || bot->GetHealthPct() > s.peelPct)
        return false;
    Unit* t = BtPvp::EnemyPlayerTarget(bot);
    return t && t->GetVictim() == bot && bot->IsWithinMeleeRange(t) && !BtPvp::IsControlled(t);
}

bool BtCcBreakTrigger::IsActive()
{
    if (!BtPvp::Get().ccBreakEnable || !BtPvp::IsControlled(bot) || ai::pvp::SapMustBeSatOut(bot))
        return false;
    if (bot->GetHealthPct() <= BtPvp::Get().trinketPct)
        return true;
    Unit* t = BtPvp::EnemyPlayerTarget(bot);
    return t && t->GetHealthPct() <= 25.0f;
}

bool BtHealerCcWindowTrigger::IsActive()
{
    if (bot->InArena() && !BtPvp::Get().healerCcEnable)
        return false;
    if (BtCcChain::ChainOn(bot))  // the chain locks the healer / off target instead
        return false;
    std::shared_ptr<BtPvp::SpellLists const> lists = BtPvp::GetSpellLists();
    if (!lists)
        return false;
    Names const& list = ClassList(lists->healerCc, bot->getClass());
    if (list.empty())
        return false;
    Unit* kill = nullptr;
    Player* healer = HealerCcCandidate(botAI, bot, kill);
    return healer && PickHealerCc(botAI, list, healer, kill, false);
}

bool BtCcHealerAction::Execute(Event /*event*/)
{
    std::shared_ptr<BtPvp::SpellLists const> lists = BtPvp::GetSpellLists();  // keeps 'name' alive below
    if (!lists)
        return false;
    Unit* kill = nullptr;
    Player* healer = HealerCcCandidate(botAI, bot, kill);
    if (!healer)
        return false;
    bool dbg = BtPvp::Get().debug;
    char const* name = PickHealerCc(botAI, ClassList(lists->healerCc, bot->getClass()), healer, kill, dbg);
    // Cast on the healer unit directly; victim is untouched, and the selection is put back even when the
    // cast fails (PlayerbotAI::CastSpell only restores it on success).
    ObjectGuid sel = bot->GetTarget();
    bool ok = name && botAI->CastSpell(name, healer);
    if (bot->GetTarget() != sel)
        bot->SetSelection(sel);
    if (ok)
        ClaimHealer(healer, bot);
    if (dbg)
        LOG_INFO("module", "[BT] {} healer cc on {} ({:.0f}%, kill target {} {:.0f}%): {} -> {}", bot->GetName(),
                 healer->GetName(), healer->GetHealthPct(), kill->GetName(), kill->GetHealthPct(),
                 name ? name : "none castable", ok ? "cast" : "failed");
    return ok;
}

// Bench 2026-11-07: Arms warrior / Disc priest have no listed stun (Concussion Blow, Shockwave, Psychic
// Horror are other specs' talents); without this check the kill-window trigger fired every tick and the
// failing action cost the team (DiscArms mirror 4:12 with kill window, 10:6 without).
bool BtStunTargetAction::isUseful()
{
    Unit* t = BtPvp::EnemyPlayerTarget(bot);
    std::shared_ptr<BtPvp::SpellLists const> lists = BtPvp::GetSpellLists();
    if (!t || !lists)
        return false;
    if (BtPvp::Get().chainEnable)  // timed: only when the current CC (ours or a teammate's) is about to end
    {
        BtCcChain::Decision d;
        return BtCcChain::Pick(botAI, bot, t, ClassList(lists->stun, bot->getClass()), nullptr, false, d);
    }
    return PickSpell(botAI, ClassList(lists->stun, bot->getClass()), t) != nullptr;
}

bool BtEscapeCcAction::isUseful()
{
    Unit* t = BtPvp::EnemyPlayerTarget(bot);
    std::shared_ptr<BtPvp::SpellLists const> lists = BtPvp::GetSpellLists();
    return t && lists && PickSpell(botAI, ClassList(lists->escape, bot->getClass()), t) != nullptr;
}

bool BtStunTargetAction::Execute(Event /*event*/)
{
    Unit* t = BtPvp::EnemyPlayerTarget(bot);
    if (!t)
        return false;
    std::shared_ptr<BtPvp::SpellLists const> lists = BtPvp::GetSpellLists();  // keeps 'name' alive below
    if (!lists)
        return false;
    if (BtPvp::Get().chainEnable)
    {
        BtCcChain::Decision d;
        return BtCcChain::Pick(botAI, bot, t, ClassList(lists->stun, bot->getClass()), nullptr, false, d) &&
               BtCcChain::Cast(botAI, bot, d, "kill-window stun");
    }
    char const* name = PickSpell(botAI, ClassList(lists->stun, bot->getClass()), t);
    bool ok = name && botAI->CastSpell(name, t);
    if (BtPvp::Get().debug)
        LOG_INFO("module", "[BT] {} stun on {} ({:.0f}%): {} -> {}", bot->GetName(), t->GetName(), t->GetHealthPct(),
                 name ? name : "none castable", ok ? "cast" : "failed");
    return ok;
}

bool BtEscapeCcAction::Execute(Event /*event*/)
{
    Unit* t = BtPvp::EnemyPlayerTarget(bot);
    if (!t)
        return false;
    std::shared_ptr<BtPvp::SpellLists const> lists = BtPvp::GetSpellLists();  // keeps 'name' alive below
    if (!lists)
        return false;
    char const* name = PickSpell(botAI, ClassList(lists->escape, bot->getClass()), t);
    bool ok = name && botAI->CastSpell(name, t);
    if (BtPvp::Get().debug)
        LOG_INFO("module", "[BT] {} peel vs {} (own {:.0f}%): {} -> {}", bot->GetName(), t->GetName(),
                 bot->GetHealthPct(), name ? name : "none castable", ok ? "cast" : "failed");
    return ok;
}

bool BtBreakCcAction::Execute(Event /*event*/)
{
    if (ai::pvp::SapMustBeSatOut(bot))
        return false;
    if (Item* item = FindPvpTrinket(bot))
    {
        // Same path as a real client click (CMSG_USE_ITEM): the core honours the medallion's
        // usable-while-controlled attributes there; CanCastSpell refuses under LOST_CONTROL.
        uint8 bagIndex = item->GetBagSlot();
        uint8 slot = item->GetSlot();
        uint8 castCount = 1;
        ObjectGuid itemGuid = item->GetGUID();
        uint32 glyphIndex = 0;
        uint8 castFlags = 0;
        uint32 targetFlag = TARGET_FLAG_NONE;

        WorldPacket packet(CMSG_USE_ITEM);
        packet << bagIndex << slot << castCount << SPELL_PVP_TRINKET << itemGuid << glyphIndex << castFlags;
        packet << targetFlag << bot->GetPackGUID();
        bot->GetSession()->HandleUseItemOpcode(packet);
        return true;
    }
    if (uint32 racial = RacialBreak(bot))
        return bot->CastSpell(bot, racial, false) == SPELL_CAST_OK;
    return false;
}

namespace
{
    // War-band peel: the attacker of our healer, if this bot is the designated peeler and it is still peelable.
    Player* PeelCandidate(Player* bot)
    {
        std::shared_ptr<BtTeam::Info const> team = BtTeam::Get(bot);  // peeler set only with Team.Peel = 1
        if (!team || !team->peelTarget || team->peeler != bot->GetGUID().GetRawValue())
            return nullptr;
        Player* t = TeamUnit(bot, team->peelTarget);
        if (!t || !t->IsAlive() || !bot->IsValidAttackTarget(t) || BtPvp::IsControlled(t) ||
            ArenaKillTargetValue::HasTurtleAura(t) || ClaimActive(t))
            return nullptr;
        return t;
    }

    char const* PickPeel(PlayerbotAI* ai, Names const& list, Unit* target, bool verbose)
    {
        Player* b = ai->GetBot();
        for (std::string const& entry : list)
        {
            char const* name = entry.c_str();
            uint32 id = SpellIdOf(ai, name);
            SpellInfo const* info = id ? sSpellMgr->GetSpellInfo(id) : nullptr;
            if (!info || b->HasSpellCooldown(id))
                continue;
            bool geo = GeometryOk(b, info, target, nullptr);
            bool dr = CcAllowed(ai, target, id);
            bool can = geo && dr && ai->CanCastSpell(name, target);  // CanCastSpell last: it builds a Spell
            if (verbose)
                LOG_INFO("module", "[BT]   {} peel '{}': id={} geo={} drOk={} canCast={} dist={:.1f}", b->GetName(), name,
                         id, geo, dr, can, b->GetDistance(target));
            if (can)
                return name;
        }
        return nullptr;
    }
}

bool BtPeelHealerTrigger::IsActive()
{
    Player* t = PeelCandidate(bot);
    if (!t)
        return false;
    std::shared_ptr<BtPvp::SpellLists const> lists = BtPvp::GetSpellLists();
    return lists && PickPeel(botAI, ClassList(lists->peel, bot->getClass()), t, false);
}

bool BtPeelHealerAction::Execute(Event /*event*/)
{
    Player* t = PeelCandidate(bot);
    std::shared_ptr<BtPvp::SpellLists const> lists = BtPvp::GetSpellLists();  // keeps 'name' alive below
    if (!t || !lists)
        return false;
    bool dbg = BtPvp::Get().debug;
    char const* name = PickPeel(botAI, ClassList(lists->peel, bot->getClass()), t, dbg);
    // Victim untouched (stays on the band focus); selection put back even when the cast fails.
    ObjectGuid sel = bot->GetTarget();
    bool ok = name && botAI->CastSpell(name, t);
    if (bot->GetTarget() != sel)
        bot->SetSelection(sel);
    if (ok)
        ClaimHealer(t, bot);  // same 2 s claim table: no second peel on it while this one is in flight
    if (dbg)
        LOG_INFO("module", "[BT] {} peels {} off the band healer: {} -> {}", bot->GetName(), t->GetName(),
                 name ? name : "none castable", ok ? "cast" : "failed");
    return ok;
}

namespace
{
    // War-band burst sync: the coordinator opens a window (team.burstUntilMs) while the focus is locked down or out
    // of his team's line of sight; every non-healer member near the focus fires its BotTactics.Warband.Team.Burst
    // list (self buffs on itself, the rest on the focus).
    Player* BurstFocus(Player* bot)
    {
        std::shared_ptr<BtTeam::Info const> team = BtTeam::Get(bot);
        if (!team || NowMs() >= team->burstUntilMs || ArenaKillTargetValue::IsHealerSpec(bot))
            return nullptr;
        Player* f = TeamUnit(bot, team->focus);
        if (!f || !f->IsAlive() || !bot->IsValidAttackTarget(f) || bot->GetDistance(f) > 40.0f)
            return nullptr;
        return f;
    }

    char const* PickBurst(PlayerbotAI* ai, Names const& list, Player* focus, Unit*& target)
    {
        Player* b = ai->GetBot();
        for (std::string const& entry : list)
        {
            char const* name = entry.c_str();
            uint32 id = SpellIdOf(ai, name);
            SpellInfo const* info = id ? sSpellMgr->GetSpellInfo(id) : nullptr;
            if (!info || b->HasSpellCooldown(id) || b->HasAura(id))
                continue;
            target = info->IsPositive() ? static_cast<Unit*>(b) : static_cast<Unit*>(focus);
            if (ai->CanCastSpell(name, target))  // last: it builds a Spell
                return name;
        }
        return nullptr;
    }
}

bool BtBurstTrigger::IsActive()
{
    Player* f = BurstFocus(bot);
    std::shared_ptr<BtPvp::SpellLists const> lists = f ? BtPvp::GetSpellLists() : nullptr;
    Unit* t = nullptr;
    return lists && PickBurst(botAI, ClassList(lists->burst, bot->getClass()), f, t);
}

bool BtBurstAction::Execute(Event /*event*/)
{
    Player* f = BurstFocus(bot);
    std::shared_ptr<BtPvp::SpellLists const> lists = BtPvp::GetSpellLists();  // keeps 'name' alive below
    if (!f || !lists)
        return false;
    Unit* t = nullptr;
    char const* name = PickBurst(botAI, ClassList(lists->burst, bot->getClass()), f, t);
    ObjectGuid sel = bot->GetTarget();
    bool ok = name && botAI->CastSpell(name, t);
    if (bot->GetTarget() != sel)
        bot->SetSelection(sel);
    if (BtPvp::Get().debug)
        LOG_INFO("module", "[BT] {} burst on {} ({:.0f}%): {} -> {}", bot->GetName(), f->GetName(), f->GetHealthPct(),
                 name ? name : "none castable", ok ? "cast" : "failed");
    return ok;
}

float BtSuppressStockBreakMultiplier::GetValue(Action* action)
{
    std::string const& name = action->getName();
    return (name == "every man for himself" || name == "will of the forsaken") ? 0.0f : 1.0f;
}

void BtPvpStrategy::InitMultipliers(std::vector<Multiplier*>& multipliers)
{
    multipliers.push_back(new BtSuppressStockBreakMultiplier(botAI));
    multipliers.push_back(new BtNoDamageOnBreakableCcMultiplier(botAI));
}

void BtPvpStrategy::InitTriggers(std::vector<TriggerNode*>& triggers)
{
    triggers.push_back(new TriggerNode("bt cc break", {NextAction("bt break cc", ACTION_EMERGENCY + 2)}));
    triggers.push_back(new TriggerNode("bt peel self", {NextAction("bt escape cc", ACTION_EMERGENCY - 5)}));
    // War-band: protect the band healer (above the kill-window stun: a dead healer loses the fight).
    triggers.push_back(new TriggerNode("bt peel healer", {NextAction("bt peel healer", ACTION_INTERRUPT + 4)}));
    triggers.push_back(new TriggerNode("bt kill window", {NextAction("bt stun target", ACTION_INTERRUPT + 2)}));
    // Above normal damage, below the kill-window stun (direct kill pressure) and the escape/break emergencies.
    triggers.push_back(new TriggerNode("bt healer cc window", {NextAction("bt cc healer", ACTION_INTERRUPT + 1)}));
    // Arena CC chain (BtCcChain.h): kill-target stun chain + off-target (healer) CC chain, timed against the
    // team's shared CC timeline. Between the kill-window stun and the healer CC / normal damage.
    triggers.push_back(new TriggerNode("bt cc chain", {NextAction("bt chain cc", ACTION_INTERRUPT + 1.5f)}));
    // Our victim sits in a damage-breakable CC: switch to the kill target (or stop hitting) before any damage.
    triggers.push_back(new TriggerNode("bt target in cc", {NextAction("bt leave cc target", ACTION_INTERRUPT + 3)}));
    // War-band burst sync: offensive cooldowns together while the focus is locked down / cut off from his healer.
    triggers.push_back(new TriggerNode("bt burst", {NextAction("bt burst", ACTION_INTERRUPT + 0.5f)}));
}
