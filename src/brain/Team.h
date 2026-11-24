/*
 * mod-bot-tactics - PvP brain, arena team coordinator (included by BrainImpl.h after the Role*.h headers).
 *
 * The coach (Core.h UpdateCoach) already keeps one sticky kill target per arena team and a "CC pending" marker. This
 * layer adds team play on top of it, each piece behind its own bit so the bench can measure it on vs off:
 *
 *   TB_BURST (1)  synced burst: no offensive cooldown into a big defensive on our damage target (Pain Suppression,
 *                 Divine Shield, Ice Block, Deterrence, IBF, Shield Wall, Dispersion; BoP / Evasion vs physical, Cloak / AMS
 *                 vs magic), held at most 6 s; a teammate's burst makes the other one CC the off-target (the window).
 *   TB_CC    (2)  CC discipline + chains: no hard CC on a target that is already in hard CC for > 1 s (overlap), none
 *                 onto a target a teammate is casting a CC at (claims), no breakable CC on the kill target a teammate is
 *                 hitting; a breakable cast-time CC announces itself (coach ccPending) so the team stops hitting it.
 *                 The chain driver puts the next CC on the off-target when ours ends (<= 0.9 s left) and opens a chain
 *                 when the kill target is below 70%; DR: only at full / half duration (BtPvp::DrAllows).
 *   TB_PEEL  (4)  healer peel: the DPS stuns / CCs / snares an enemy on our healer (healer < 70% or 2 on it); a stun
 *                 also on the kill target, a breakable CC on it only with the healer < 40%.
 *   TB_LOS   (8)  LOS: a melee below 55% out of our healer's LOS for > 2 s walks back into it (the kill target follows).
 *   TB_FOCUS (32) coach kill target: an enemy healer is -25 in the score unless it is below 35% or in hard CC (not a kill that
 *                 gets healed through)
 *   TB_DRY (256)  healer-only 1v1: the healer that is ahead (HP, then mana) closes in and damages, the other defends
 *   TB_EFFHEAL (128) Disc: no top-ups / PoM on a healthy team, Renew < 75%, Penance top-up < 70%, shield < 88% (mana policy)
 *   TB_MANA (64)  healer: damage spells only above 60% mana (RoleHealer.h; default 30%) - arena 2v2 healers are out of mana by 60-80 s
 *   TB_PEEL_CHEAP (16)  the peel with only cheap CC: rogue Gouge / Blind, warrior Intimidating Shout on an enemy on our
 *                 healer that is not the kill target, then the snare; no stun / Strangulate spent (other classes: off).
 *                 Bench tm6, full TB_PEEL: rogue + Disc 22-10, DK + Holy paladin 12-19 (stun / Strangulate spent).
 *
 * Switch: per bot from the arena bench (".bench arena ... team=<A bits>/<B bits>"), else BotTactics.Brain.Team (bits,
 * default 0). Arena only. Every hold / action goes to lastExecAction ("team ...") for the recorder.
 *
 * Threading: a plan per coach key (arena instance + team); all bots of one arena are on one map thread.
 */

#ifndef MOD_BOT_TACTICS_BRAIN_TEAM_H
#define MOD_BOT_TACTICS_BRAIN_TEAM_H

namespace BrainImpl
{
    enum TeamBit : uint32
    {
        TB_BURST = 1,
        TB_CC = 2,
        TB_PEEL = 4,
        TB_LOS = 8,
        TB_PEEL_CHEAP = 16,
        TB_FOCUS = 32,
        TB_MANA = 64,
        TB_EFFHEAL = 128,
        TB_DRY = 256
    };

    // Group team mode (world PvP / battlegrounds): a group (BG: the side) with a real player in it plays as a team
    // like a war-band - BotTactics.Group.Team.Enable (default 0) switches it, BotTactics.Group.Team.Bits selects the
    // pieces (default TB_BURST | TB_PEEL | TB_WFOCUS | TB_WBURST | TB_GUARD = 3589). Random-bot groups without a real
    // player stay as before. Live 2026-11-17: band #2 (5, lvl 74-78) killed Red + 3 companions for 0 losses - it
    // focused healers / executes and burst when the focus was locked down; the companions had no team layer at all.
    enum WorldTeamBit : uint32
    {
        TB_WFOCUS = 512,   // kill target like the band: healer first (reachable), execute < 30%, defensives up worse
        TB_WBURST = 1024,  // burst window: the focus is locked down (hard CC >= 1.2 s, or < 35% without a defensive) ->
                           // every bot in reach fires its offensive cooldowns for 4 s
        TB_GUARD = 2048    // defensives on the endangered ally (the owner / our healer first): Intervene, Hand of
                           // Protection / Sacrifice; TB_PEEL also protects the owner
    };
    std::atomic<bool> g_groupTeamOn{false};
    std::atomic<uint32> g_groupTeamBits{3589};

    std::atomic<uint32> g_teamCfg{0};
    std::mutex g_teamOvLock;
    std::unordered_map<uint64, uint32> g_teamOv;
    std::atomic<bool> g_anyTeamOv{false};

    struct TeamPlan
    {
        struct Claim
        {
            uint64 by = 0;
            uint32 until = 0;
        };
        std::unordered_map<uint64, Claim> claims;   // victim raw guid -> CC in flight
        std::unordered_map<uint64, uint32> burstMs; // bot -> last burst cast
        std::unordered_map<uint64, uint32> wantMs;  // bot -> first held burst (0 = none)
        std::unordered_map<uint64, uint32> peelMs;  // bot -> last peel action
        std::unordered_map<uint64, uint32> losMs;   // bot -> out of healer LOS since
        std::unordered_map<uint64, uint32> guardMs; // bot -> last guard action (group mode)
        // group mode: the real player of this coach (checked every 2 s), the burst window, the logged focus
        uint64 human = 0;
        uint32 humanMs = 0;
        bool humanChecked = false;
        uint32 windowUntil = 0;
        uint64 windowOn = 0;
        uint64 loggedKill = 0;
    };
    std::unordered_map<uint64, TeamPlan> g_plans;

    TeamPlan& PlanOf(Ctx& c)
    {
        std::lock_guard<std::mutex> lock(g_teamOvLock);
        return g_plans[c.s->coachKey];
    }

    // Group mode: the real player in the bot's group (alive or dead, any distance), refreshed every 2 s per coach.
    uint64 TeamHumanRaw(Ctx& c)
    {
        TeamPlan& pl = PlanOf(c);
        if (pl.humanChecked && c.now - pl.humanMs < 2000)
            return pl.human;
        pl.humanChecked = true;
        pl.humanMs = c.now;
        pl.human = 0;
        if (Group* g = c.bot->GetGroup())
            for (GroupReference* ref = g->GetFirstMember(); ref; ref = ref->next())
            {
                Player* p = ref->GetSource();
                if (p && p != c.bot && p->IsInWorld() && p->GetMap() == c.bot->GetMap() && IsRealPlayer(p))
                {
                    pl.human = p->GetGUID().GetRawValue();
                    break;
                }
            }
        return pl.human;
    }

    // The real player of the group when he is alive and with us (in c.allies), else nullptr.
    Player* TeamHuman(Ctx& c)
    {
        uint64 raw = TeamHumanRaw(c);
        if (!raw)
            return nullptr;
        for (Player* a : c.allies)
            if (a->GetGUID().GetRawValue() == raw)
                return a;
        return nullptr;
    }

    uint32 TeamBits(Ctx& c)
    {
        if (c.world)
        {
            // group mode: world PvP / battleground (not a duel), a real player in the group, at least one teammate
            if (!g_groupTeamOn.load(std::memory_order_relaxed) || c.bot->duel || c.bounded || c.allies.size() < 2 ||
                !TeamHumanRaw(c))
                return 0;
            if (g_anyTeamOv.load(std::memory_order_relaxed))
            {
                std::lock_guard<std::mutex> lock(g_teamOvLock);
                auto it = g_teamOv.find(c.bot->GetGUID().GetRawValue());
                if (it != g_teamOv.end())
                    return it->second;
            }
            return g_groupTeamBits.load(std::memory_order_relaxed);
        }
        if (!c.bg)
            return 0;
        if (g_anyTeamOv.load(std::memory_order_relaxed))
        {
            std::lock_guard<std::mutex> lock(g_teamOvLock);
            auto it = g_teamOv.find(c.bot->GetGUID().GetRawValue());
            if (it != g_teamOv.end())
                return it->second;
        }
        return g_teamCfg.load(std::memory_order_relaxed);
    }

    // offensive cooldowns (first rank / single rank ids)
    bool TeamBurstSpell(uint32 id)
    {
        static std::unordered_set<uint32> const S = {51713, 14177, 13750, 51690, 1719, 46924, 12292, 12472, 12042, 11129,
                                                     49206, 49016, 47568, 19574, 3045, 53434, 47241, 47193, 10060, 31884,
                                                     50334, 16166, 2825, 32182};
        if (S.count(id))
            return true;
        uint32 first = sSpellMgr->GetFirstSpellInChain(id);
        return first && S.count(first);
    }

    bool TeamHardCcSpell(SpellInfo const* si)
    {
        if (si->HasEffect(SPELL_EFFECT_CHARGE) || si->HasEffect(SPELL_EFFECT_CHARGE_DEST) || si->HasEffect(SPELL_EFFECT_JUMP) ||
            si->HasEffect(SPELL_EFFECT_JUMP_DEST))
            return false;
        uint64 hard = (1ULL << MECHANIC_STUN) | (1ULL << MECHANIC_FEAR) | (1ULL << MECHANIC_CHARM) | (1ULL << MECHANIC_DISORIENTED) |
                      (1ULL << MECHANIC_SAPPED) | (1ULL << MECHANIC_POLYMORPH) | (1ULL << MECHANIC_HORROR) |
                      (1ULL << MECHANIC_KNOCKOUT) | (1ULL << MECHANIC_SLEEP) | (1ULL << MECHANIC_BANISH);
        if (si->GetAllEffectsMechanicMask() & hard)
            return true;
        return si->HasAura(SPELL_AURA_MOD_STUN) || si->HasAura(SPELL_AURA_MOD_FEAR) || si->HasAura(SPELL_AURA_MOD_CONFUSE);
    }

    bool TeamBreakable(SpellInfo const* si) { return BtPvp::BreaksOnDamage(si) || si->HasAura(SPELL_AURA_MOD_FEAR); }

    Player* TeamKill(Ctx& c)
    {
        Player* k = c.co->kill ? ObjectAccessor::FindPlayer(c.co->kill) : nullptr;
        if (k && std::find(c.enemies.begin(), c.enemies.end(), k) == c.enemies.end())
            k = nullptr;
        return k;
    }

    // The enemy we crowd-control: the enemy healer unless it is the kill target, else the other enemy.
    Player* TeamOff(Ctx& c, Player* kill)
    {
        Player* off = nullptr;
        for (Player* e : c.enemies)
        {
            if (e == kill)
                continue;
            if (!off || (IsHealerP(e) && !IsHealerP(off)))
                off = e;
        }
        return off;
    }

    // A big defensive on the target: a burst into it is wasted (physical / magic aware).
    bool TeamBigDefensive(Player* bot, Unit* t)
    {
        if (!t)
            return false;
        if (DamageImmune(t))
            return true;
        for (uint32 a : {33206u, 498u, 48792u, 871u, 47585u})
            if (t->HasAura(a))
                return true;
        bool physical = IsMeleeP(bot) || bot->getClass() == CLASS_HUNTER;
        if (physical && (PhysImmune(t) || t->HasAura(26669) || t->HasAura(5277)))
            return true;
        if (!physical && (t->HasAura(31224) || t->HasAura(48707)))
            return true;
        return false;
    }

    // ------------------------------------------------------------------------------------------------
    // gate: called by Cast (Core.h) right before the cast. true = hold this cast.
    // ------------------------------------------------------------------------------------------------
    bool TeamHold(Ctx& c, Unit* tgt, uint32 id, SpellInfo const* si)
    {
        uint32 bits = TeamBits(c);
        if (!bits || !si)
            return false;
        Player* bot = c.bot;
        bool hostile = tgt && tgt != bot && bot->IsHostileTo(tgt);
        if ((bits & TB_BURST) && !hostile && TeamBurstSpell(id))
        {
            // tm2: no waiting for a window (tm1 bench: holding until a CC window cost the tempo - rogue + Disc mirror
            // 9-20 for the holding side, Arms + Disc 4-12); only no burst into a big defensive on our damage target,
            // at most 6 s. The window is made instead: a burst asks the teammate to CC the off-target (TeamTick).
            TeamPlan& pl = PlanOf(c);
            uint64 me = bot->GetGUID().GetRawValue();
            Player* dt = DamageTarget(c);
            bool def = dt && TeamBigDefensive(bot, dt) && Hp(bot) >= 45.0f;
            uint32& want = pl.wantMs[me];
            if (!def)
            {
                want = 0;
                return false;
            }
            if (!want)
                want = c.now;
            if (c.now - want < 6000)
            {
                Act(c, "team: hold burst (defensive up)");
                return true;
            }
            return false;
        }
        if ((bits & TB_CC) && hostile && TeamHardCcSpell(si))
        {
            // overlap: the target is already in hard CC for more than 1 s
            if (HardCcLeft(tgt) > 1000)
            {
                Act(c, "team: hold cc (overlap)");
                return true;
            }
            TeamPlan& pl = PlanOf(c);
            uint64 me = bot->GetGUID().GetRawValue();
            auto it = pl.claims.find(tgt->GetGUID().GetRawValue());
            if (it != pl.claims.end() && it->second.by != me && c.now < it->second.until)
            {
                Act(c, "team: hold cc (teammate casting one)");
                return true;
            }
            // a breakable CC on the kill target while a teammate damages it: it breaks at once
            if (TeamBreakable(si) && c.co->kill == tgt->GetGUID() && !(tgt->GetVictim() == bot && Hp(bot) < 50.0f))
                for (Player* a : c.allies)
                    if (a != bot && !IsHealerP(a) && a->GetVictim() == tgt)
                    {
                        Act(c, "team: hold cc (kill target, teammate on it)");
                        return true;
                    }
        }
        return false;
    }

    // after a successful cast
    void TeamOnCast(Ctx& c, Unit* tgt, uint32 id, SpellInfo const* si)
    {
        uint32 bits = TeamBits(c);
        if (!bits || !si)
            return;
        Player* bot = c.bot;
        uint64 me = bot->GetGUID().GetRawValue();
        if ((bits & TB_BURST) && TeamBurstSpell(id))
        {
            TeamPlan& pl = PlanOf(c);
            pl.burstMs[me] = c.now;
            pl.wantMs[me] = 0;
        }
        if ((bits & TB_CC) && tgt && tgt != bot && TeamHardCcSpell(si))
        {
            int32 ct = si->CalcCastTime(bot);
            if (ct > 0)
            {
                TeamPlan& pl = PlanOf(c);
                pl.claims[tgt->GetGUID().GetRawValue()] = TeamPlan::Claim{me, c.now + uint32(ct) + 400};
                if (TeamBreakable(si))
                {
                    c.co->ccPending = tgt->GetGUID();
                    c.co->ccPendingMs = c.now;  // DamageTarget: no damage into it for 1.5 s
                }
            }
        }
    }

    // ------------------------------------------------------------------------------------------------
    // actions (called by the role ticks after survival). true = acted.
    // ------------------------------------------------------------------------------------------------
    bool TeamTryCc(Ctx& c, Player* t, uint32 first, char const* what)
    {
        if (!first || !t)
            return false;
        uint32 id = Rank(c, first);
        if (!id || OnCd(c.bot, id) || !BtPvp::DrAllows(t, id))
            return false;
        if (first == P_SCREAM)
            return false;  // AoE around us: the healer's own logic places it
        if (first == W_INTIMIDATE || first == L_HOWL)
        {
            Player* kill = TeamKill(c);
            if (FearImmune(t) || (kill && kill != t && Dist(t, kill) < 12.0f))
                return false;
        }
        return Cast(c, t, first, what);
    }

    // Single-target CC a class puts on the off-target (rank-1 ids; the kit's own CC comes after these).
    std::vector<uint32> const& TeamClassCc(Player* bot)
    {
        static std::vector<uint32> const none;
        static std::vector<uint32> const rogue = {2094, 1776};          // Blind, Gouge
        static std::vector<uint32> const warrior = {5246};             // Intimidating Shout
        static std::vector<uint32> const mage = {118};                 // Polymorph
        static std::vector<uint32> const dk = {47476};                 // Strangulate
        static std::vector<uint32> const hunter = {19503};             // Scatter Shot
        static std::vector<uint32> const lock = {5782, 6789};          // Fear, Death Coil
        static std::vector<uint32> const pal = {20066, 853};           // Repentance, Hammer of Justice
        static std::vector<uint32> const druid = {33786};              // Cyclone
        static std::vector<uint32> const shaman = {51514};             // Hex
        static std::vector<uint32> const priest = {64044};             // Psychic Horror (Shadow)
        switch (bot->getClass())
        {
            case CLASS_ROGUE: return rogue;
            case CLASS_WARRIOR: return warrior;
            case CLASS_MAGE: return mage;
            case CLASS_DEATH_KNIGHT: return dk;
            case CLASS_HUNTER: return hunter;
            case CLASS_WARLOCK: return lock;
            case CLASS_PALADIN: return pal;
            case CLASS_DRUID: return druid;
            case CLASS_SHAMAN: return shaman;
            case CLASS_PRIEST: return priest;
            default: return none;
        }
    }

    bool TeamChain(Ctx& c, Kit const& k, uint32 bits)
    {
        Player* bot = c.bot;
        Player* kill = TeamKill(c);
        Player* off = TeamOff(c, kill);
        if (!off || DamageImmune(off) || !kill)
            return false;
        if (IsHealerP(bot))
        {
            float low = 100.0f;
            for (Player* a : c.allies)
                low = std::min(low, Hp(a));
            if (low < 55.0f)
                return false;
        }
        int32 left = HardCcLeft(off);
        TeamPlan& pl = PlanOf(c);
        bool mateBurst = false;
        for (auto const& kv : pl.burstMs)
            if (kv.first != bot->GetGUID().GetRawValue() && c.now - kv.second < 6000)
                mateBurst = true;
        // TB_CC: the next link when ours ends, a chain opened on a low kill target; TB_BURST: a teammate's burst opens one
        bool chain = (bits & TB_CC) && left > 0 && left <= 900;
        bool open = left == 0 && (((bits & TB_CC) && Hp(kill) < 70.0f) || ((bits & TB_BURST) && mateBurst));
        if (!chain && !open)
            return false;
        char const* what = chain ? "team: cc chain (off-target)" : "team: cc off-target";
        // tm3: the class's off-target CCs first (tm1: the kits hold only the kill-window / peel CC - a Sub rogue has no
        // ccHealer, a Disc only the Psychic Scream - and the driver fired ~once per 16 matches)
        for (uint32 cc : TeamClassCc(bot))
            if (TeamTryCc(c, off, cc, what))
                return true;
        // Psychic Scream: only next to the off-target with the kill target out of its radius
        if (bot->getClass() == CLASS_PRIEST && Dist(bot, off) <= 7.0f && Dist(bot, kill) > 10.0f && !FearImmune(off) &&
            BtPvp::DrAllows(off, Rank(c, P_SCREAM)) && Cast(c, bot, P_SCREAM, what))
            return true;
        for (uint32 cc : k.ccHealer)
            if (TeamTryCc(c, off, cc, what))
                return true;
        if (TeamTryCc(c, off, k.stun, what))
            return true;
        if (k.ccShort != k.stun && TeamTryCc(c, off, k.ccShort, what))
            return true;
        return false;
    }

    // TB_PEEL_CHEAP: the peel CCs that cost the kill no stun - rogue Gouge / Blind, warrior Intimidating Shout (rank-1 ids)
    std::vector<uint32> const& TeamCheapPeelCc(Player* bot)
    {
        static std::vector<uint32> const none;
        static std::vector<uint32> const rogue = {1776, 2094};  // Gouge, Blind
        static std::vector<uint32> const warrior = {5246};      // Intimidating Shout
        switch (bot->getClass())
        {
            case CLASS_ROGUE: return rogue;
            case CLASS_WARRIOR: return warrior;
            default: return none;
        }
    }

    bool TeamPeel(Ctx& c, Kit const& k, bool cheap, Player* h)
    {
        Player* bot = c.bot;
        if (h == bot)
            h = nullptr;
        if (!h || IsHealerP(bot))
            return false;
        if (cheap && TeamCheapPeelCc(bot).empty())
            return false;
        TeamPlan& pl = PlanOf(c);
        uint32& last = pl.peelMs[bot->GetGUID().GetRawValue()];
        if (c.now - last < 1500)
            return false;
        Player* att = nullptr;
        int n = 0;
        for (Player* e : c.enemies)
        {
            if (IsHealerP(e) || Controlled(e))
                continue;
            bool on = IsMeleeP(e) ? Dist(e, h) <= 6.0f && (e->GetVictim() == h || e->GetTarget() == h->GetGUID())
                                  : (e->GetVictim() == h || e->GetTarget() == h->GetGUID()) && Dist(e, h) < 40.0f && Los(e, h);
            if (on)
            {
                ++n;
                if (!att || Dist(bot, e) < Dist(bot, att))
                    att = e;
            }
        }
        if (!att || (Hp(h) >= 70.0f && n < 2) || PhysImmune(att))
            return false;
        Player* kill = TeamKill(c);
        if (cheap)
        {
            // only the cheap CC, never on the kill target (the stun / Strangulate stay for the kill); then the snare
            if (att != kill)
                for (uint32 cc : TeamCheapPeelCc(bot))
                    if (TeamTryCc(c, att, cc, "team: peel cc (cheap)"))
                    {
                        last = c.now;
                        return true;
                    }
        }
        // a stun is fine on anyone; a breakable CC on the kill target only when the healer is in real danger
        else if (k.stun && TeamTryCc(c, att, k.stun, "team: peel stun"))
        {
            last = c.now;
            return true;
        }
        bool cheapCc = att != kill || Hp(h) < 40.0f;
        if (!cheap && cheapCc)
        {
            for (uint32 cc : {k.ccShort, k.ccHealer[0], k.ccHealer[1]})
                if (cc && cc != k.stun && TeamTryCc(c, att, cc, "team: peel cc"))
                {
                    last = c.now;
                    return true;
                }
        }
        if (IsMeleeP(att) && !Slowed(att) && !att->HasAura(A_HOF))
        {
            uint32 sl = bot->IsWithinMeleeRange(att) && k.slowMelee ? k.slowMelee : k.slowRanged;
            if (sl && !SnareImmune(c, att, sl) && Cast(c, att, sl, "team: peel snare"))
            {
                last = c.now;
                return true;
            }
        }
        return false;
    }

    bool TeamLos(Ctx& c)
    {
        Player* bot = c.bot;
        Player* h = c.healer && c.healer != bot ? c.healer : nullptr;
        if (!h || IsHealerP(bot) || !IsMeleeP(bot) || Rooted(bot))
            return false;
        TeamPlan& pl = PlanOf(c);
        uint32& since = pl.losMs[bot->GetGUID().GetRawValue()];
        if (Los(bot, h) && Dist(bot, h) < 38.0f)
        {
            since = 0;
            return false;
        }
        if (!since)
            since = c.now;
        Player* kill = TeamKill(c);
        if (Hp(bot) >= 55.0f || c.now - since < 2000 || (kill && Hp(kill) < 25.0f && bot->IsWithinMeleeRange(kill)))
            return false;
        MoveTo(c, h->GetPositionX(), h->GetPositionY(), h->GetPositionZ(), "team: back into healer los");
        return true;
    }

    // TB_FOCUS: kill-target score. A healer that is healing and kiting is the slowest kill in a 2v2 (rogue mirror: the side whose
    // DPS spent 65% of the time on the enemy healer lost, the winners 43%): the coach prefers a DPS and takes the healer only
    // when it is low or cannot heal (hard CC) - then it is the kill.
    float TeamCoachAdjust(Ctx& c, Player* e)
    {
        // group mode; in an arena only with the bench's team override (".bench arena ... team=3589/0": the group
        // coordinator measured in 5v5)
        uint32 tb = TeamBits(c);
        if (c.world || (tb & (TB_WFOCUS | TB_WBURST | TB_GUARD)))
        {
            if (!(tb & TB_WFOCUS))
                return 0.0f;
            // group mode, like the war-band kill order (WarBands.cpp KillScore) on top of the coach score
            // (100 - HP%, +30 non-healer, +80 target of a teammate the brain does not drive, +35 / +20 sticky, our CC
            // -100, immune -200, master's order +1000):
            float adj = 0.0f;
            // a reachable enemy healer first (+30 cancels the coach's non-healer term, +60 the band's healer bonus)
            if (IsHealerP(e))
                for (Player* a : c.allies)
                    if (Dist(a, e) <= 40.0f && Los(a, e))
                    {
                        adj += 90.0f;
                        break;
                    }
            // execute range far ahead (band: 30%, +150)
            if (Hp(e) <= 30.0f)
                adj += 150.0f;
            // a big defensive running (Pain Suppression, Shield Wall, IBF, Evasion vs our melee ...): a worse target
            if (TeamBigDefensive(c.bot, e))
                adj -= 35.0f;
            // a tank (Defensive Stance / Righteous Fury / Frost Presence) last
            if (e->HasAura(71) || e->HasAura(25780) || e->HasAura(48263))
                adj -= 15.0f;
            // the target of the owner (or an old-AI teammate) only helps (+30 of the coach's +80): no order = the
            // kill order above, an order ("attack" / skull) wins anyway (+1000)
            for (Player* a : c.allies)
            {
                if (a == c.bot || IsHealerP(a) || BrainDriven(a))
                    continue;
                Unit* v = a->GetVictim();
                if (!v)
                    v = ObjectAccessor::GetUnit(*a, a->GetTarget());
                if (v == e)
                {
                    adj -= 50.0f;
                    break;
                }
            }
            return adj;
        }
        // team.focus_sync (arena R1c, 3v3 / 5v5): score bonus for an enemy melee that sits on one of our ranged DPS.
        // Rogue + mage + priest mirror 2026-11-21 (16 matches, before the first death): the two DPS hit the same enemy
        // 54% of the time - the rogue is on the enemy mage (Mutilate 9.1 vs 2.6 on the rogue), the mage fights the rogue
        // that is on it (Ice Lance 4.7 vs 2.7, Deep Freeze 1.9 vs 0.2). With the bonus the coach names that melee: our
        // melee comes back to it (focus and peel in one).
        float sync = 0.0f;
        if (float fs = Pm(c, PRM_TEAM_FOCUS_SYNC); fs > 0.5f && !c.bot->duel && IsMeleeP(e) && !IsHealerP(e) && !Controlled(e))
        {
            int dps = 0;
            bool on = false;
            for (Player* a : c.allies)
            {
                if (IsHealerP(a))
                    continue;
                ++dps;
                if (!IsMeleeP(a) && BrainDriven(a) && Dist(e, a) <= 8.0f && (e->GetVictim() == a || e->GetTarget() == a->GetGUID()))
                    on = true;
            }
            if (dps >= 2 && on)
                sync = fs;
        }
        // team.focus_healer (arena R1b): the enemy healer is the kill target for the DPS classes named by the bits
        // (+60 = the coach's +30 for a non-healer and the reach / sticky margins). Warrior and DK mirrors 2026-11-20/21:
        // the DPS is on the enemy healer 0.5% of the time before the first death, the healer casts 9.4 Flash Heals per
        // match and is interrupted 0.0 times.
        if (uint32 fh = uint32(Pm(c, PRM_TEAM_FOCUS_HEALER)))
            if (IsHealerP(e) && !c.bot->duel)
                for (Player* a : c.allies)
                {
                    if (IsHealerP(a) || !BrainDriven(a))
                        continue;
                    uint32 bit = 32;
                    if (IsMeleeP(a))
                        switch (a->getClass())
                        {
                            case CLASS_WARRIOR: bit = 1; break;
                            case CLASS_DEATH_KNIGHT: bit = 2; break;
                            case CLASS_PALADIN: bit = 4; break;
                            case CLASS_ROGUE: bit = 8; break;
                            default: bit = 16; break;
                        }
                    if (fh & bit)
                        return 60.0f;
                }
        if (!(TeamBits(c) & TB_FOCUS) || !IsHealerP(e))
            return sync;
        if (Hp(e) < 35.0f || HardCcLeft(e) >= 1500)
            return 0.0f;
        return -25.0f;
    }

    // ------------------------------------------------------------------------------------------------
    // group mode (world PvP / battlegrounds with a real player in the group)
    // ------------------------------------------------------------------------------------------------
    // Self-cast offensive cooldowns per class (rank-1 ids; Cast skips the ones the bot does not know / has on cooldown).
    std::vector<uint32> const& TeamClassBurst(Player* bot)
    {
        static std::vector<uint32> const none;
        static std::vector<uint32> const rogue = {13750, 51713, 14177};         // Adrenaline Rush, Shadow Dance, Cold Blood
        static std::vector<uint32> const warrior = {1719, 12292};              // Recklessness, Death Wish
        static std::vector<uint32> const mage = {12472, 12042, 11129};         // Icy Veins, Arcane Power, Combustion
        static std::vector<uint32> const dk = {47568};                         // Empower Rune Weapon
        static std::vector<uint32> const hunter = {3045};                      // Rapid Fire
        static std::vector<uint32> const lock = {47241};                       // Metamorphosis
        static std::vector<uint32> const pal = {31884};                        // Avenging Wrath
        static std::vector<uint32> const druid = {50334};                      // Berserk
        static std::vector<uint32> const shaman = {16166, 2825, 32182};        // Elemental Mastery, Bloodlust, Heroism
        switch (bot->getClass())
        {
            case CLASS_ROGUE: return rogue;
            case CLASS_WARRIOR: return warrior;
            case CLASS_MAGE: return mage;
            case CLASS_DEATH_KNIGHT: return dk;
            case CLASS_HUNTER: return hunter;
            case CLASS_WARLOCK: return lock;
            case CLASS_PALADIN: return pal;
            case CLASS_DRUID: return druid;
            case CLASS_SHAMAN: return shaman;
            default: return none;
        }
    }

    // One log line per focus change of a group-mode coach (live diagnosis: "[Brain] group of Red focus -> X").
    void TeamLogFocus(Ctx& c, TeamPlan& pl)
    {
        uint64 k = c.co->kill ? c.co->kill.GetRawValue() : 0;
        if (k == pl.loggedKill)
            return;
        pl.loggedKill = k;
        Player* kp = k ? ObjectAccessor::FindPlayer(c.co->kill) : nullptr;
        Player* hu = pl.human ? ObjectAccessor::FindPlayer(ObjectGuid(pl.human)) : nullptr;
        if (!kp)
            return;
        LOG_INFO("module", "[Brain] group of {} focus -> {} ({:.0f}%{}{}{})", hu ? hu->GetName() : "?", kp->GetName(),
                 Hp(kp), IsHealerP(kp) ? ", healer" : "", c.order == kp ? ", ordered" : "",
                 Hp(kp) <= 30.0f ? ", execute" : "");
    }

    // TB_WBURST: the kill target is locked down (hard CC >= 1.2 s, or below 35% without a big defensive): a 4 s window in
    // which every bot of the group in reach fires its offensive cooldowns (the band's "burst on X (locked down)").
    bool TeamBurstWindow(Ctx& c, TeamPlan& pl)
    {
        Player* bot = c.bot;
        Player* kill = TeamKill(c);
        if (!kill || DamageImmune(kill))
            return false;
        bool open = c.now < pl.windowUntil && pl.windowOn == kill->GetGUID().GetRawValue();
        if (!open)
        {
            int32 cc = HardCcLeft(kill);
            // our breakable CC (Polymorph, Blind, Fear ...) is no window: DamageTarget does not hit it
            bool locked = (cc >= 1200 && !InBreakableCc(kill)) || (Hp(kill) < 35.0f && !TeamBigDefensive(bot, kill));
            if (!locked || (pl.windowOn == kill->GetGUID().GetRawValue() && c.now - pl.windowUntil < 8000))
                return false;  // one window per target per 12 s
            pl.windowUntil = c.now + 4000;
            pl.windowOn = kill->GetGUID().GetRawValue();
            Player* hu = pl.human ? ObjectAccessor::FindPlayer(ObjectGuid(pl.human)) : nullptr;
            LOG_INFO("module", "[Brain] group of {} burst on {} ({}, {:.0f}%)", hu ? hu->GetName() : "?", kill->GetName(),
                     cc >= 1200 ? "locked down" : "low", Hp(kill));
        }
        if (IsHealerP(bot) || Dist(bot, kill) > (IsMeleeP(bot) ? 10.0f : 36.0f))
            return false;
        for (uint32 id : TeamClassBurst(bot))
            if (Cast(c, bot, id, "team: burst window"))
                return true;
        return false;
    }

    // TB_GUARD: the most endangered teammate (the owner / our healer count double) gets a defensive from us.
    bool TeamGuard(Ctx& c, TeamPlan& pl, Player* human)
    {
        Player* bot = c.bot;
        uint8 cls = bot->getClass();
        if (cls != CLASS_WARRIOR && cls != CLASS_PALADIN)
            return false;
        uint32& last = pl.guardMs[bot->GetGUID().GetRawValue()];
        if (c.now - last < 1000)
            return false;
        Player* best = nullptr;
        float bestDanger = 0.0f;
        bool bestPhys = false;
        for (Player* a : c.allies)
        {
            if (a == bot || DamageImmune(a))
                continue;
            int n = 0, phys = 0;
            for (Player* e : c.enemies)
            {
                bool on = e->GetVictim() == a || e->GetTarget() == a->GetGUID();
                if (!on || Controlled(e))
                    continue;
                ++n;
                if ((IsMeleeP(e) || e->getClass() == CLASS_HUNTER) && Dist(e, a) <= 8.0f)
                    ++phys;
            }
            if (!n)
                continue;
            float danger = (100.0f - Hp(a)) + 15.0f * float(n - 1);
            if (a == human || a == c.healer)
                danger *= 1.5f;
            if (danger > bestDanger)
            {
                bestDanger = danger;
                best = a;
                bestPhys = phys > 0;
            }
        }
        if (!best)
            return false;
        float hp = Hp(best);
        bool acted = false;
        if (cls == CLASS_WARRIOR)
        {
            // Intervene (8-25 yd, defensive stance): the next melee / ranged attack on him hits us
            if (hp < 60.0f && Dist(bot, best) >= 8.0f && Cast(c, best, 3411, "team: intervene"))
                acted = true;
        }
        else
        {
            // Hand of Protection vs physical damage at <= 30% (no Forbearance); Hand of Sacrifice at < 50%
            if (hp < 30.0f && bestPhys && !best->HasAura(25771) && !PhysImmune(best) && Cast(c, best, 1022, "team: hand of protection"))
                acted = true;
            else if (hp < 50.0f && !best->HasAura(6940) && Cast(c, best, 6940, "team: hand of sacrifice"))
                acted = true;
        }
        if (acted)
            last = c.now;
        return acted;
    }

    // team.kill_window (arena R1, default 0). Replays 2026-11-18 (rogue + Disc vs X + Disc, 225 matches): the rogue
    // team's kills came with the enemy healer in hard CC in the last 4 s in 109 of 132; Ret + Disc and DK + Disc put
    // 0.0 s of hard CC on the enemy healer per match and won only by mana attrition (first death at 89-127 s).
    //   a) the kill target is below team.window_hp (50) and the enemy healer is free: our CC on the healer
    //   b) the enemy healer is in hard CC (ours or a human teammate's Blind / Sap / stun) for >= 1.5 s: offensive
    //      cooldowns now. Nothing is held for it (tm1: holding cost the tempo).
    bool TeamKillWindow(Ctx& c, Kit const& k)
    {
        Player* bot = c.bot;
        Player* kill = TeamKill(c);
        if (!kill || DamageImmune(kill))
            return false;
        Player* off = TeamOff(c, kill);
        if (!off || !IsHealerP(off) || DamageImmune(off))
            return false;
        bool def = TeamBigDefensive(bot, kill);
        int32 left = HardCcLeft(off);
        if (left >= 1500 && !def && !IsHealerP(bot) && Dist(bot, kill) <= (IsMeleeP(bot) ? 10.0f : 36.0f))
            for (uint32 id : TeamClassBurst(bot))
                if (Cast(c, bot, id, "team: window burst (healer cc'd)"))
                    return true;
        if (left > 0 || def || Hp(kill) >= Pm(c, PRM_TEAM_WINDOW_HP))
            return false;
        if (IsHealerP(bot))
            for (Player* a : c.allies)
                if (Hp(a) < 55.0f)
                    return false;
        TeamPlan& pl = PlanOf(c);
        uint64 me = bot->GetGUID().GetRawValue();
        uint64 offRaw = off->GetGUID().GetRawValue();
        auto it = pl.claims.find(offRaw);
        if (it != pl.claims.end() && it->second.by != me && c.now < it->second.until)
            return false;
        char const* what = "team: window cc (enemy healer)";
        bool done = false;
        for (uint32 cc : TeamClassCc(bot))
            if (!done && TeamTryCc(c, off, cc, what))
                done = true;
        if (!done && bot->getClass() == CLASS_PRIEST && Dist(bot, off) <= 7.0f && Dist(bot, kill) > 10.0f && !FearImmune(off) &&
            BtPvp::DrAllows(off, Rank(c, P_SCREAM)) && Cast(c, bot, P_SCREAM, what))
            done = true;
        for (uint32 cc : k.ccHealer)
            if (!done && TeamTryCc(c, off, cc, what))
                done = true;
        if (done)
            pl.claims[offRaw] = TeamPlan::Claim{me, c.now + 1800};  // the teammate does not put a second CC on top
        return done;
    }

    // team.def_trade (arena R1, default 0): the enemy's kill window is "our healer in CC". While our healer is in hard
    // CC for >= 2 s and an enemy is on us, the personal defensive comes at team.def_trade_hp (70) instead of
    // the role's low-HP threshold. Paladin: only the bubble, below 50% (Divine Protection would lock it by Forbearance).
    bool TeamDefTrade(Ctx& c, Kit const& k)
    {
        Player* bot = c.bot;
        if (IsHealerP(bot))
            return false;
        Player* h = c.healer && c.healer != bot ? c.healer : nullptr;
        if (!h || HardCcLeft(h) < 2000)
            return false;
        float hp = Hp(bot);
        if (hp >= Pm(c, PRM_TEAM_DEF_TRADE_HP) || DamageImmune(bot))
            return false;
        bool phys = false, magic = false;
        for (Player* e : c.enemies)
        {
            if (Controlled(e) || IsHealerP(e) || (e->GetVictim() != bot && e->GetTarget() != bot->GetGUID()))
                continue;
            if (IsMeleeP(e) || e->getClass() == CLASS_HUNTER)
            {
                if (Dist(e, bot) <= (IsMeleeP(e) ? 8.0f : 40.0f))
                    phys = true;
            }
            else if (Dist(e, bot) <= 40.0f && Los(e, bot))
                magic = true;
        }
        if (!phys && !magic)
            return false;
        char const* what = "team: defensive (healer cc'd)";
        switch (bot->getClass())
        {
            case CLASS_PALADIN:
                return hp < 50.0f && k.immune && !bot->HasAura(25771) && !bot->HasAura(61987) && Cast(c, bot, k.immune, what);
            case CLASS_ROGUE:
                if (phys && !bot->HasAura(5277) && Cast(c, bot, 5277, what))  // Evasion
                    return true;
                return magic && !bot->HasAura(31224) && Cast(c, bot, 31224, what);  // Cloak of Shadows
            case CLASS_DRUID:
                return !bot->HasAura(22812) && Cast(c, bot, 22812, what);  // Barkskin
            case CLASS_SHAMAN:
                return !bot->HasAura(30823) && Cast(c, bot, 30823, what);  // Shamanistic Rage
            case CLASS_PRIEST:
                return hp < 50.0f && Cast(c, bot, 47585, what);  // Dispersion
            case CLASS_HUNTER:
                return hp < 50.0f && k.immune && Cast(c, bot, k.immune, what);  // Deterrence
            default:
                break;
        }
        if (k.defMajor && !bot->HasAura(Rank(c, k.defMajor)) && Cast(c, bot, k.defMajor, what))
            return true;
        return k.defMinor && hp < 50.0f && !bot->HasAura(Rank(c, k.defMinor)) && Cast(c, bot, k.defMinor, what);
    }

    // One call per role tick (after survival / interrupts).
    bool TeamTick(Ctx& c, Kit const& k)
    {
        // arena R1 switches (Params, default 0), independent of the team bits
        if (!c.world && !c.bot->duel)
        {
            // ctl.mode (Control.h): the control layer - healer CC for kill windows, peels, chains
            if (CtlTick(c, k))
                return true;
            if (Pm(c, PRM_TEAM_DEF_TRADE) > 0.5f && TeamDefTrade(c, k))
                return true;
            if (Pm(c, PRM_TEAM_KILL_WINDOW) > 0.5f && TeamKillWindow(c, k))
                return true;
        }
        uint32 bits = TeamBits(c);
        if (!bits)
            return false;
        if (c.world || (bits & (TB_WFOCUS | TB_WBURST | TB_GUARD)))
        {
            TeamPlan& pl = PlanOf(c);
            Player* human = TeamHuman(c);
            TeamLogFocus(c, pl);
            if ((bits & TB_GUARD) && TeamGuard(c, pl, human))
                return true;
            // peel for our healer first, then for the owner
            if (bits & (TB_PEEL | TB_PEEL_CHEAP))
            {
                if (TeamPeel(c, k, !(bits & TB_PEEL), c.healer))
                    return true;
                if (human && human != c.healer && TeamPeel(c, k, !(bits & TB_PEEL), human))
                    return true;
            }
            if ((bits & TB_WBURST) && TeamBurstWindow(c, pl))
                return true;
            if ((bits & (TB_CC | TB_BURST)) && TeamChain(c, k, bits))
                return true;
            return false;
        }
        if ((bits & (TB_PEEL | TB_PEEL_CHEAP)) && TeamPeel(c, k, !(bits & TB_PEEL), c.healer))
            return true;
        if ((bits & (TB_CC | TB_BURST)) && TeamChain(c, k, bits))
            return true;
        if ((bits & TB_LOS) && TeamLos(c))
            return true;
        return false;
    }
}  // namespace BrainImpl

namespace Brain
{
    void SetTeam(ObjectGuid guid, int bits)
    {
        std::lock_guard<std::mutex> lock(BrainImpl::g_teamOvLock);
        if (bits < 0)
            BrainImpl::g_teamOv.erase(guid.GetRawValue());
        else
            BrainImpl::g_teamOv[guid.GetRawValue()] = uint32(bits);
        BrainImpl::g_anyTeamOv = !BrainImpl::g_teamOv.empty();
    }
}

#endif
