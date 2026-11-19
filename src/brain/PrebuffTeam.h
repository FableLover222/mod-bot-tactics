/*
 * mod-bot-tactics - PvP brain: team prebuff in the preparation phase (owner, rated 2v2 with the companion Disc priest: "I
 * don't see my priest prebuff"). Arena preparation (STATUS_WAIT_JOIN, gates closed, ~60 s) and the battleground
 * preparation: every bot buffs the WHOLE team (the real player included), class-correct for 3.3.5, one GCD per tick,
 * each buff only when missing. Cause of the old silence: playerbots' own party buffs (Fortitude / Spirit ...) stand down
 * in arenas (PriestRebuffHold: IsInPvpCombat is true for every arena bot), so nothing was ever cast.
 *
 * Timeline (msLeft = Battleground::GetStartDelayTime): long-lasting buffs at once; short ones (Ice Barrier 60 s, Mana
 * Shield, totems) in the last ~20 / 15 s; the opener cover (Fear Ward, PW:Shield on the partner most likely opened on,
 * Renew, Prayer of Mending, own shield) in the last ~9 s. Below 90% mana nothing left to buff = drink (prep has free regen).
 * Switches: BotTactics.Prebuff.Arena / BotTactics.Prebuff.Bg (default 1).
 */

namespace BrainImpl
{
    std::atomic<bool> g_prebuffArena{true}, g_prebuffBg{true};

    enum : uint32
    {
        PT_FORT = 1243, PT_PFORT = 21562, PT_SPIRIT = 14752, PT_PSPIRIT = 27681, PT_SHADOWPROT = 976, PT_PSHADOWPROT = 27683,
        PT_AI = 1459, PT_AB = 23028, PT_FOCUSMAGIC = 54646, PT_MOTW = 1126, PT_GOTW = 21849,
        PT_KINGS = 20217, PT_GKINGS = 25898, PT_MIGHT = 19740, PT_GMIGHT = 25782, PT_WISDOM = 19742, PT_GWISDOM = 25894,
        PT_AURA_DEVOTION = 465, PT_AURA_RETRI = 7294, PT_AURA_CONC = 19746, PT_SEAL_COMMAND = 20375, PT_SEAL_RIGHT = 21084,
        PT_BSHOUT = 6673, PT_CSHOUT = 469, PT_HORN = 57330, PT_TRUESHOT = 19506, PT_HEALTHSTONE = 6201,
        PT_SHADOWFORM = 15473
    };

    // an aura of this spell family (rank chain of `first`) on t with at least minMs left, optionally cast by `caster`
    bool FamAura(Unit* t, uint32 first, uint32 minMs = 0, ObjectGuid caster = ObjectGuid::Empty)
    {
        uint32 id = sSpellMgr->GetFirstSpellInChain(first);
        if (!id)
            id = first;
        for (int g = 0; id && g < 24; ++g)
        {
            Aura* a = caster.IsEmpty() ? t->GetAura(id) : t->GetAura(id, caster);
            if (a && (!minMs || a->GetDuration() < 0 || uint32(a->GetDuration()) >= minMs))
                return true;
            uint32 nx = sSpellMgr->GetNextSpellInChain(id);
            if (nx == id)
                break;
            id = nx;
        }
        return false;
    }

    struct PbTry
    {
        uint32 ms = 0;
        uint8 n = 0;
    };
    std::unordered_map<uint64, PbTry> g_pbTry;  // guarded by g_stLock

    uint64 PbKey(Player* bot, Unit* t, uint32 first)
    {
        return bot->GetGUID().GetRawValue() * 0x9E3779B97F4A7C15ull ^ (t ? t->GetGUID().GetRawValue() * 0xC2B2AE3D27D4EB4Full : 0) ^ first;
    }

    // at most 3 successful casts per (bot, target, spell) in 90 s: a buff that never shows up must not hold the queue
    bool PbAllow(Ctx& c, Unit* t, uint32 first, uint8 max = 3)
    {
        std::lock_guard<std::mutex> lock(g_stLock);
        auto it = g_pbTry.find(PbKey(c.bot, t, first));
        if (it == g_pbTry.end())
            return true;
        if (c.now - it->second.ms > 90000)
            return true;
        return it->second.n < max;
    }

    void PbNote(Ctx& c, Unit* t, uint32 first)
    {
        std::lock_guard<std::mutex> lock(g_stLock);
        if (g_pbTry.size() > 4096)
            g_pbTry.clear();
        PbTry& e = g_pbTry[PbKey(c.bot, t, first)];
        if (c.now - e.ms > 90000)
            e.n = 0;
        e.ms = c.now;
        ++e.n;
    }

    bool PbReagents(Player* bot, uint32 id)
    {
        SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
        if (!si)
            return false;
        for (uint8 i = 0; i < MAX_SPELL_REAGENTS; ++i)
            if (si->Reagent[i] > 0 && si->ReagentCount[i] > 0 && !bot->HasItemCount(uint32(si->Reagent[i]), uint32(si->ReagentCount[i])))
                return false;
        return true;
    }

    bool PbReach(Ctx& c, Unit* t, uint32 id)
    {
        if (t == c.bot)
            return true;
        SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
        return si && Dist(c.bot, t) <= si->GetMaxRange(true, c.bot) - 0.5f && Los(c.bot, t);
    }

    // one buff cast: known (rank by the bot's spells), reagents in the bags, attempt budget, then the brain's Cast
    bool PbCast(Ctx& c, Unit* t, uint32 first, char const* what)
    {
        uint32 id = Rank(c, first);
        if (!id || !PbReagents(c.bot, id) || !PbAllow(c, t, first))
            return false;
        if (Cast(c, t, first, what))
        {
            PbNote(c, t, first);
            LOG_INFO("module", "PREBUFF {} -> {}: {} ({})", c.bot->GetName(), t->GetName(), what, id);
            return true;
        }
        return false;
    }

    // Single / group buff for the team: `wants` filters the receivers. The group spell (Prayer / Gift / Brilliance) goes
    // out on self when two or more receivers in our group miss the buff and the reagents are in the bags.
    template <class F>
    bool PbGive(Ctx& c, std::vector<Player*> const& team, uint32 single, uint32 group, F wants, char const* what, bool dropForm = false,
                uint32 minMs = 240000)
    {
        Player* bot = c.bot;
        std::vector<Player*> miss;
        for (Player* p : team)
            if (wants(p) && !FamAura(p, single, minMs) && !(group && FamAura(p, group, minMs)))
                miss.push_back(p);
        if (miss.empty())
            return false;
        auto drop = [&]()
        {
            if (!dropForm)
                return;
            if (bot->getClass() == CLASS_PRIEST && bot->HasAura(PT_SHADOWFORM))
                bot->RemoveAurasDueToSpell(PT_SHADOWFORM);
            else if (bot->getClass() == CLASS_DRUID && (bot->GetShapeshiftForm() == FORM_CAT || bot->GetShapeshiftForm() == FORM_BEAR ||
                                                        bot->GetShapeshiftForm() == FORM_DIREBEAR))
                bot->RemoveAurasByType(SPELL_AURA_MOD_SHAPESHIFT);
        };
        uint32 gid = group ? Rank(c, group) : 0;
        if (gid && miss.size() >= 2 && PbReagents(bot, gid) && PbAllow(c, bot, group))
        {
            bool allGrouped = bot->GetGroup() != nullptr;
            for (Player* p : miss)
                if (p->GetGroup() != bot->GetGroup() || Dist(bot, p) > 28.0f)
                    allGrouped = false;
            if (allGrouped)
            {
                drop();
                if (PbCast(c, bot, group, what))
                    return true;
            }
        }
        if (!Rank(c, single))
            return false;
        for (Player* p : miss)
            if (PbReach(c, p, Rank(c, single)))
            {
                drop();
                if (PbCast(c, p, single, what))
                    return true;
            }
        return false;
    }

    // how likely the enemy opens on this player: healer, cloth, leather, mail, plate
    float PbRisk(Player* p)
    {
        float r = (RoleOf(p) & 2) ? 3.0f : 0.0f;
        switch (p->getClass())
        {
            case CLASS_PRIEST: case CLASS_MAGE: case CLASS_WARLOCK: r += 2.0f; break;
            case CLASS_ROGUE: case CLASS_DRUID: r += 1.0f; break;
            case CLASS_HUNTER: case CLASS_SHAMAN: r += 0.5f; break;
            default: break;
        }
        return r;
    }

    bool PbHasItemNamed(Player* p, char const* part)
    {
        auto chk = [&](Item* it) { return it && it->GetTemplate() && it->GetTemplate()->Name1.find(part) != std::string::npos; };
        for (uint8 s = INVENTORY_SLOT_ITEM_START; s < INVENTORY_SLOT_ITEM_END; ++s)
            if (chk(p->GetItemByPos(INVENTORY_SLOT_BAG_0, s)))
                return true;
        for (uint8 b = INVENTORY_SLOT_BAG_START; b < INVENTORY_SLOT_BAG_END; ++b)
            if (Bag* bag = p->GetBagByPos(b))
                for (uint32 i = 0; i < bag->GetBagSize(); ++i)
                    if (chk(bag->GetItemByPos(uint8(i))))
                        return true;
        return false;
    }

    bool PbManaUser(Player* p) { return p->getPowerType() == POWER_MANA; }

    // ---- per class -------------------------------------------------------------------------------------------------

    bool PbPriest(Ctx& c, std::vector<Player*> const& team, std::vector<Player*> const& foes, int32 msLeft, Player* partner)
    {
        Player* bot = c.bot;
        bool foeShadow = foes.empty();
        bool foeFear = false;
        for (Player* e : foes)
        {
            if (e->getClass() == CLASS_WARLOCK || e->getClass() == CLASS_PRIEST || e->getClass() == CLASS_DEATH_KNIGHT)
                foeShadow = true;
            if (e->getClass() == CLASS_WARLOCK || e->getClass() == CLASS_PRIEST || e->getClass() == CLASS_WARRIOR)
                foeFear = true;
        }
        if (PbGive(c, team, PT_FORT, PT_PFORT, [](Player*) { return true; }, "prebuff fortitude", true))
            return true;
        if (PbGive(c, team, PT_SPIRIT, PT_PSPIRIT, PbManaUser, "prebuff divine spirit", true))
            return true;
        if (foeShadow && PbGive(c, team, PT_SHADOWPROT, PT_PSHADOWPROT, [](Player*) { return true; }, "prebuff shadow protection", true))
            return true;
        if (msLeft >= 0 && msLeft > 14000)
            return false;
        // the opener cover, last ~14 s: Fear Ward (the partner most at risk vs a fear comp, else the partner), then
        // shield / Renew / Prayer of Mending on the partner, then our own shield
        Player* fw = partner ? partner : bot;
        if (foeFear)
        {
            float best = partner ? PbRisk(partner) : -1.0f;
            for (Player* p : team)
                if (p != bot && PbRisk(p) > best)
                {
                    best = PbRisk(p);
                    fw = p;
                }
            if (PbRisk(bot) > best + 0.1f && !(partner && team.size() <= 2))
                fw = bot;
        }
        if (!FamAura(fw, P_FEARWARD) && PbReach(c, fw, Rank(c, P_FEARWARD) ? Rank(c, P_FEARWARD) : P_FEARWARD) &&
            PbCast(c, fw, P_FEARWARD, "prebuff fear ward"))
            return true;
        if (msLeft >= 0 && msLeft > 9000)
            return false;
        Player* t = partner ? partner : bot;
        if (t != bot && !t->HasAura(P_WEAKSOUL) && !FamAura(t, P_SHIELD) && PbCast(c, t, P_SHIELD, "prebuff pw:shield (partner)"))
            return true;
        if (t != bot && !FamAura(t, P_RENEW, 0, bot->GetGUID()) && PbCast(c, t, P_RENEW, "prebuff renew (partner)"))
            return true;
        if (t != bot && !t->HasAura(P_POM_BUFF) && !t->HasAura(P_POM) && PbCast(c, t, P_POM, "prebuff prayer of mending"))
            return true;
        if (!bot->HasAura(P_WEAKSOUL) && !FamAura(bot, P_SHIELD) && PbCast(c, bot, P_SHIELD, "prebuff pw:shield (self)"))
            return true;
        if (t == bot && !FamAura(bot, P_RENEW, 0, bot->GetGUID()) && PbCast(c, bot, P_RENEW, "prebuff renew (self)"))
            return true;
        return false;
    }

    bool PbMage(Ctx& c, std::vector<Player*> const& team, Player* partner)
    {
        if (PbGive(c, team, PT_AI, PT_AB, PbManaUser, "prebuff arcane intellect"))
            return true;
        if (partner && PbManaUser(partner) && !(partner->getClass() == CLASS_MAGE) && !FamAura(partner, PT_FOCUSMAGIC, 0, c.bot->GetGUID()) &&
            Rank(c, PT_FOCUSMAGIC) && !partner->HasAura(54646) && PbReach(c, partner, Rank(c, PT_FOCUSMAGIC)) &&
            PbCast(c, partner, PT_FOCUSMAGIC, "prebuff focus magic"))
            return true;
        return false;
    }

    bool PbDruid(Ctx& c, std::vector<Player*> const& team)
    {
        if (PbGive(c, team, PT_MOTW, PT_GOTW, [](Player*) { return true; }, "prebuff mark of the wild", true))
            return true;
        // Thorns on a melee teammate (our own: on self vs a melee opponent is in PrebuffSelf)
        for (Player* p : team)
            if (p != c.bot && IsMeleeP(p) && !FamAura(p, B_THORNS, 240000) && Rank(c, B_THORNS) && PbReach(c, p, Rank(c, B_THORNS)))
            {
                if (c.bot->GetShapeshiftForm() == FORM_CAT || c.bot->GetShapeshiftForm() == FORM_BEAR ||
                    c.bot->GetShapeshiftForm() == FORM_DIREBEAR)
                    c.bot->RemoveAurasByType(SPELL_AURA_MOD_SHAPESHIFT);
                if (PbCast(c, p, B_THORNS, "prebuff thorns (teammate)"))
                    return true;
            }
        return false;
    }

    bool PbPaladin(Ctx& c, std::vector<Player*> const& team, int32 /*msLeft*/)
    {
        Player* bot = c.bot;
        uint8 tab = AiFactory::GetPlayerSpecTab(bot);
        struct Bl
        {
            uint32 single, great;
        };
        Bl const kings{PT_KINGS, PT_GKINGS}, might{PT_MIGHT, PT_GMIGHT}, wisdom{PT_WISDOM, PT_GWISDOM};
        auto mine = [&](Player* p)
        {
            return FamAura(p, PT_KINGS, 0, bot->GetGUID()) || FamAura(p, PT_GKINGS, 0, bot->GetGUID()) || FamAura(p, PT_MIGHT, 0, bot->GetGUID()) ||
                   FamAura(p, PT_GMIGHT, 0, bot->GetGUID()) || FamAura(p, PT_WISDOM, 0, bot->GetGUID()) || FamAura(p, PT_GWISDOM, 0, bot->GetGUID());
        };
        for (Player* p : team)
        {
            Bl const& w = (RoleOf(p) & 2) ? wisdom : (IsMeleeP(p) || p->getClass() == CLASS_HUNTER) ? might : kings;
            if (FamAura(p, w.single, 240000) || FamAura(p, w.great, 240000) || mine(p))
                continue;
            if (!PbReach(c, p, Rank(c, w.single) ? Rank(c, w.single) : w.single))
                continue;
            if (PbCast(c, p, w.great, "prebuff greater blessing") || PbCast(c, p, w.single, "prebuff blessing"))
                return true;
        }
        // aura (ours) and seal; the Holy tree's own are in PrebuffSelf
        if (tab != 0)
        {
            uint32 aura = tab == 2 ? PT_AURA_RETRI : PT_AURA_DEVOTION;
            bool have = false;
            for (uint32 a : std::initializer_list<uint32>{PT_AURA_DEVOTION, PT_AURA_RETRI, PT_AURA_CONC, 32223u})
                if (FamAura(bot, a, 0, bot->GetGUID()))
                    have = true;
            if (!have && PbCast(c, bot, aura, "prebuff paladin aura"))
                return true;
            bool seal = false;
            for (uint32 sl : std::initializer_list<uint32>{PT_SEAL_COMMAND, PT_SEAL_RIGHT, 31801u, 53736u, 20166u, 20165u})
                if (uint32 id = Rank(c, sl))
                    if (bot->HasAura(id))
                        seal = true;
            if (!seal && (PbCast(c, bot, PT_SEAL_COMMAND, "prebuff seal of command") || PbCast(c, bot, PT_SEAL_RIGHT, "prebuff seal of righteousness")))
                return true;
        }
        return false;
    }

    bool PbShout(Ctx& c, std::vector<Player*> const& team, uint32 first, char const* what)
    {
        Player* bot = c.bot;
        if (!Rank(c, first))
            return false;
        bool miss = false;
        for (Player* p : team)
            if (Dist(bot, p) <= 28.0f && !FamAura(p, first, 120000))
                miss = true;
        return miss && PbCast(c, bot, first, what);
    }

    // true = a cast went out
    bool PbClass(Ctx& c, std::vector<Player*> const& team, std::vector<Player*> const& foes, int32 msLeft, Player* partner)
    {
        Player* bot = c.bot;
        uint8 tab = AiFactory::GetPlayerSpecTab(bot);
        switch (bot->getClass())
        {
            case CLASS_PRIEST: return PbPriest(c, team, foes, msLeft, partner);
            case CLASS_MAGE: return PbMage(c, team, partner);
            case CLASS_DRUID: return PbDruid(c, team);
            case CLASS_PALADIN: return PbPaladin(c, team, msLeft);
            case CLASS_WARRIOR:
                return PbShout(c, team, tab == 2 ? PT_CSHOUT : PT_BSHOUT, tab == 2 ? "prebuff commanding shout" : "prebuff battle shout");
            case CLASS_DEATH_KNIGHT: return PbShout(c, team, PT_HORN, "prebuff horn of winter");
            case CLASS_HUNTER:
            {
                bool aspect = false;
                for (uint32 a : std::initializer_list<uint32>{H_DRAGONHAWK, H_HAWK, H_VIPER})
                    if (FamAura(bot, a))
                        aspect = true;
                if (!aspect && (PbCast(c, bot, H_DRAGONHAWK, "prebuff aspect of the dragonhawk") || PbCast(c, bot, H_HAWK, "prebuff aspect of the hawk")))
                    return true;
                if (Rank(c, PT_TRUESHOT) && !FamAura(bot, PT_TRUESHOT, 0) && PbCast(c, bot, PT_TRUESHOT, "prebuff trueshot aura"))
                    return true;
                return false;
            }
            case CLASS_WARLOCK:
                return !PbHasItemNamed(bot, "Healthstone") && PbCast(c, bot, PT_HEALTHSTONE, "prebuff create healthstone");
            default: return false;
        }
    }

    // gate proof: in the last 1.5 s of the preparation, once per bot, the auras this bot cast on every teammate
    void PbGateDump(Ctx& c, std::vector<Player*> const& team, int32 msLeft)
    {
        if (msLeft > 1500 || !PbAllow(c, c.bot, 0xD2, 1))
            return;
        PbNote(c, c.bot, 0xD2);
        std::string out;
        for (Player* p : team)
        {
            out += p->GetName() + "(" + std::to_string(p->getClass()) + ")[";
            for (auto const& kv : p->GetAppliedAuras())
            {
                Aura const* a = kv.second->GetBase();
                if (a->GetCasterGUID() == c.bot->GetGUID() && kv.second->IsPositive() && !a->GetSpellInfo()->IsPassive() && a->GetSpellInfo()->SpellName[0])
                    out += std::string(a->GetSpellInfo()->SpellName[0]) + ",";
            }
            out += "] ";
        }
        LOG_INFO("module", "PREBUFF-GATE {} (class {}) msLeft {} cast by me: {}", c.bot->GetName(), c.bot->getClass(), msLeft, out);
    }

    // the preparation tick of one bot; true = the brain cast something (one GCD per tick)
    bool PrebuffTeam(Player* bot, PlayerbotAI* ai, Battleground* bg)
    {
        bool arena = bg->isArena();
        if (!(arena ? g_prebuffArena : g_prebuffBg).load(std::memory_order_relaxed))
            return false;
        if (!bot->IsAlive() || bot->IsMounted() || bot->IsInCombat() || Casting(bot) || bot->HasUnitState(UNIT_STATE_LOST_CONTROL) || bot->GetMap() == nullptr)
            return false;
        Ctx c;
        c.bot = bot;
        c.ai = ai;
        c.s = &StateOf(bot);
        c.now = getMSTime();
        c.world = true;
        c.pv = PrmRow(bot->GetGUID().GetRawValue(), bot->getClass(), AiFactory::GetPlayerSpecTab(bot));
        int32 msLeft = bg->GetStartDelayTime();
        std::vector<Player*> team, foes;
        for (auto const& kv : bg->GetPlayers())
        {
            Player* p = kv.second;
            if (!p || !p->IsAlive() || p->GetMap() != bot->GetMap())
                continue;
            if (p->GetBgTeamId() != bot->GetBgTeamId())
            {
                if (arena)
                    foes.push_back(p);
                continue;
            }
            if (p == bot || arena || (bot->GetGroup() && p->GetGroup() == bot->GetGroup()))
                team.push_back(p);
        }
        // others first (the partner is the first other teammate: the one most at risk), the bot itself last
        Player* partner = nullptr;
        {
            float best = -1.0f;
            for (Player* p : team)
                if (p != bot && PbRisk(p) > best)
                {
                    best = PbRisk(p);
                    partner = p;
                }
        }
        std::sort(team.begin(), team.end(), [&](Player* a, Player* b) { return (a == bot) < (b == bot); });
        PbGateDump(c, team, msLeft);
        if (PbClass(c, team, foes, msLeft, partner))
            return true;
        // own buffs (forms, armor, shields, totems...); the timed ones wait for their window
        Player* opp = nullptr;
        for (Player* e : foes)
            if (!opp || (IsMeleeP(e) && !IsMeleeP(opp)))
                opp = e;
        Unit* es = (bot->getClass() == CLASS_SHAMAN && partner) ? partner : nullptr;
        if (PrebuffSelf(c, opp, msLeft, es))
            return true;
        // free regeneration: be at full mana at the gates
        if (bot->getPowerType() == POWER_MANA && ManaPct(bot) < 90.0f && msLeft > 4000 && bot->getStandState() != UNIT_STAND_STATE_SIT)
        {
            if (PbAllow(c, bot, 0xD1, 255))
            {
                std::lock_guard<std::mutex> lock(g_stLock);
                PbTry& e = g_pbTry[PbKey(bot, bot, 0xD1)];
                if (c.now - e.ms > 3000)
                {
                    e.ms = c.now;
                    e.n = 0;
                    ai->DoSpecificAction("drink", Event(), true);
                }
            }
        }
        return false;
    }
}  // namespace BrainImpl
