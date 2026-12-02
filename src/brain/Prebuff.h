/*
 * mod-bot-tactics - PvP brain: prebuff during the duel countdown (owner feedback 2026-11-14: "the mage started a duel
 * without Ice Barrier, the shaman dropped no totems"). The 3 s countdown is free time: self buffs, absorbs, forms and
 * totems go up before the first hit. Self-targeted spells only (nothing hostile before the duel starts); each one only
 * when it is missing; one GCD per call, in priority order per class / spec.
 */

namespace BrainImpl
{
    // ids of spells whose spec headers may not be registered (Prebuff only needs the rank-1 id)
    enum : uint32
    {
        PB_EARTHSHIELD = 974, PB_WATERSHIELD = 52127, PB_SACREDSHIELD = 53601, PB_SEAL_WISDOM = 20166
    };

    // a totem of this element (SUMMON_SLOT_TOTEM_FIRE + 0 fire, 1 earth, 2 water, 3 air) is down
    bool TotemUp(Player* bot, uint8 element)
    {
        return !bot->m_SummonSlot[SUMMON_SLOT_TOTEM_FIRE + element].IsEmpty();
    }

    bool PreAura(Ctx& c, uint32 first, char const* what)
    {
        uint32 id = Rank(c, first);
        return id && !c.bot->HasAura(id) && Cast(c, c.bot, first, what);
    }

    bool PreTotem(Ctx& c, uint8 element, uint32 first, char const* what)
    {
        return Rank(c, first) && !TotemUp(c.bot, element) && Cast(c, c.bot, first, what);
    }

    // true = a buff went out this tick
    // msLeft < 0: duel countdown; >= 0: arena / BG preparation, ms until the gates open (timed buffs wait for their window);
    // esTarget: the partner who gets our Earth Shield
    bool PrebuffSelf(Ctx& c, Player* opp, int32 msLeft, Unit* esTarget)
    {
        bool const prep = msLeft >= 0;
        Player* bot = c.bot;
        if (Casting(bot) || bot->IsMounted())
            return false;
        uint8 tab = AiFactory::GetPlayerSpecTab(bot);
        bool oppMelee = opp && IsMeleeP(opp);
        // team.soulwell, receiver side (owner 2026-12-02, Yoko 2v2 parena_20261202_123151: with a HUMAN warlock nothing
        // ran the warlock-side rule below, Mia had no healthstone): in the arena preparation a bot without a Fel
        // Healthstone whose team has a warlock gets the stone that warlock's Soulwell makes (Improved Healthstone
        // talent 18692 / 18693 -> 36893 / 36894, else 36892)
        if (prep && bot->getClass() != CLASS_WARLOCK && Pm(c, PRM_TEAM_SOULWELL) > 0.5f &&
            !bot->HasItemCount(36892, 1) && !bot->HasItemCount(36893, 1) && !bot->HasItemCount(36894, 1))
            if (Battleground* sbg = bot->GetBattleground())
                if (sbg->isArena())
                    if (Group* g = bot->GetGroup())
                        for (GroupReference* r = g->GetFirstMember(); r; r = r->next())
                        {
                            Player* w = r->GetSource();
                            if (!w || w == bot || w->getClass() != CLASS_WARLOCK || !w->IsInWorld() ||
                                w->GetBattleground() != sbg || w->GetBgTeamId() != bot->GetBgTeamId())
                                continue;
                            uint32 const stone = w->HasTalent(18693, w->GetActiveSpec()) ? 36894u
                                                 : w->HasTalent(18692, w->GetActiveSpec()) ? 36893u : 36892u;
                            if (bot->AddItem(stone, 1))
                                LOG_INFO("module", "[Brain] soulwell: {} took a healthstone from {}'s soulwell", bot->GetName(),
                                         w->GetName());
                            break;
                        }
        switch (bot->getClass())
        {
            case CLASS_MAGE:
            {
                if (!MageArmorUp(bot))
                {
                    uint32 armor = tab == 2 ? (oppMelee ? M_ICEARMOR : M_MOLTEN) : (tab == 1 ? M_MOLTEN : M_MAGEARMOR);
                    if (Cast(c, bot, armor, "prebuff armor"))
                        return true;
                }
                bool const late = !prep || msLeft <= 22000;  // Ice Barrier / Mana Shield last 60 s
                if (late && PreAura(c, M_BARRIER, "prebuff ice barrier"))
                    return true;
                // (mage.fable_variant MF_PET: the glyphed permanent elemental counts; the countdown Ctx has no param row)
                bool const permPet = (uint32(PrmRow(bot->GetGUID().GetRawValue(), CLASS_MAGE, tab)[PRM_MAGE_FABLE_VARIANT].load(
                                         std::memory_order_relaxed)) & 1u) != 0;
                if (tab == 2 && !WaterElemental(bot, permPet) && Cast(c, bot, M_ELEMENTAL, "prebuff water elemental"))
                    return true;
                if (late && !bot->HasAuraType(SPELL_AURA_SCHOOL_ABSORB) && !bot->HasAuraType(SPELL_AURA_MANA_SHIELD) &&
                    Cast(c, bot, 1463, "prebuff mana shield"))
                    return true;
                return false;
            }
            case CLASS_PRIEST:
            {
                if (tab == 2 && PreAura(c, S_FORM, "prebuff shadowform"))
                    return true;
                if (PreAura(c, P_INNERFIRE, "prebuff inner fire"))
                    return true;
                if (!prep && opp && opp->getClass() == CLASS_WARRIOR && PreAura(c, P_FEARWARD, "prebuff fear ward"))
                    return true;
                if (!prep && !bot->HasAura(P_WEAKSOUL) && PreAura(c, P_SHIELD, "prebuff pw:shield"))
                    return true;
                if (tab == 2 && PreAura(c, S_VE, "prebuff vampiric embrace"))
                    return true;
                return false;
            }
            case CLASS_SHAMAN:
            {
                if (tab == 2 && Rank(c, PB_EARTHSHIELD))
                {
                    Unit* es = esTarget ? esTarget : bot;
                    if (!es->HasAura(Rank(c, PB_EARTHSHIELD), bot->GetGUID()) && Cast(c, es, PB_EARTHSHIELD, "prebuff earth shield"))
                        return true;
                }
                if (PreAura(c, PB_WATERSHIELD, "prebuff water shield"))
                    return true;
                if (prep && msLeft > 15000)  // totems at the gates
                    return false;
                if (PreTotem(c, 1, 8071, "prebuff stoneskin totem"))  // earth
                    return true;
                if (PreTotem(c, 0, tab == 0 && Rank(c, 30706) ? 30706u : 8227u, "prebuff fire totem"))
                    return true;
                if (PreTotem(c, 2, 5675, "prebuff mana spring totem"))  // water
                    return true;
                if (PreTotem(c, 3, 3738, "prebuff wrath of air totem"))  // air
                    return true;
                return false;
            }
            case CLASS_WARLOCK:
            {
                uint32 fa = Rank(c, L_FELARMOR), da = Rank(c, L_DEMONARMOR);
                if (!(fa && bot->HasAura(fa)) && !(da && bot->HasAura(da)) &&
                    (Cast(c, bot, L_FELARMOR, "prebuff fel armor") || Cast(c, bot, L_DEMONARMOR, "prebuff demon armor")))
                    return true;
                if (LockSoulLink(c, "prebuff soul link"))
                    return true;
                // warlock.circle_gate (Fable review 2026-11-28; fair bench: 0.33 teleports per match - the circle was placed
                // where the fight was, never 10+ yd away when a melee arrived): the Demonic Circle goes down at the gate in the
                // arena preparation, the last seconds before the doors open
                // team.soulwell (owner 2026-11-28 "give it automatically for everyone in warlocks team"): the Soulwell of the
                // arena preparation without its ritual - every teammate (humans too) without a Fel Healthstone gets the one this
                // warlock's Soulwell makes (Improved Healthstone 0 / 1 / 2: 36892 / 36893 / 36894). Bench before: the priest and
                // the shaman had none (potions only), the warlock 0.77 stones per match.
                if (prep && Pm(c, PRM_TEAM_SOULWELL) > 0.5f)
                    if (Battleground* sbg = bot->GetBattleground())
                        if (sbg->isArena())
                            if (Group* g = bot->GetGroup())
                            {
                                uint32 const stone = bot->HasTalent(18693, bot->GetActiveSpec()) ? 36894u
                                                     : bot->HasTalent(18692, bot->GetActiveSpec()) ? 36893u : 36892u;
                                for (GroupReference* r = g->GetFirstMember(); r; r = r->next())
                                {
                                    Player* m = r->GetSource();
                                    if (!m || !m->IsInWorld() || m->GetBattleground() != sbg || m->GetBgTeamId() != bot->GetBgTeamId())
                                        continue;
                                    if (m->HasItemCount(36892, 1) || m->HasItemCount(36893, 1) || m->HasItemCount(36894, 1))
                                        continue;
                                    if (m->AddItem(stone, 1))
                                        LOG_DEBUG("module", "[Brain] soulwell: {} gave {} a healthstone", bot->GetName(), m->GetName());
                                }
                            }
                {
                    Battleground* gbg = prep ? bot->GetBattleground() : nullptr;
                    if (gbg && gbg->isArena() && msLeft <= 8000 && Pm(c, PRM_WARLOCK_CIRCLE_GATE) > 0.5f && !bot->HasAura(LA_DCIRCLE) &&
                        Cast(c, bot, L_DCSUM, "prebuff demonic circle (gate)"))
                        return true;
                }
                float mana = ManaPct(bot);
                if (mana < 90.0f && Hp(bot) > 80.0f && Cast(c, bot, L_LIFETAP, "prebuff life tap"))
                    return true;
                // warlock.r1 LR_STONE (the countdown Ctx has no param row): a healthstone before the fight when we carry
                // none - in a duel it is the warlock's only item heal (core.no_duel_potions)
                if ((!prep || msLeft > 6000) && !bot->IsInCombat() && LockR1Row(bot, LR_STONE) && !FindHealItem(bot, true) &&
                    bot->HasItemCount(6265, 1) && Cast(c, bot, L_HSCREATE, "prebuff healthstone"))
                    return true;
                return false;
            }
            case CLASS_DRUID:
            {
                // druid.feral bit 1 (Feral R1): the duel countdown is two GCDs long. Mark of the Wild + Thorns used both, the
                // fight began in caster form and the enemy opened on us (vs Arms: our opener in 34% of the duels, 70% of
                // those won; without it 12%). So: Mark of the Wild, Cat Form, Prowl (off the GCD); no Thorns.
                // (the countdown Ctx has no param row)
                if (tab == 1 && !prep && !bot->IsInCombat() &&
                    (uint32(PrmRow(bot->GetGUID().GetRawValue(), CLASS_DRUID, tab)[PRM_DRUID_FERAL].load(std::memory_order_relaxed)) & 1u) != 0)
                {
                    if (bot->HasStealthAura())
                        return false;
                    if (bot->GetShapeshiftForm() == FORM_CAT)
                        return Cast(c, bot, 5215, "prebuff prowl");
                    if (PreAura(c, 1126, "prebuff mark of the wild"))
                        return true;
                    return Cast(c, bot, 768, "prebuff cat form");
                }
                if (PreAura(c, 1126, "prebuff mark of the wild"))
                    return true;
                // (the self casts of this class log like PbCast does: the PREBUFF lines had no form / Prowl entries)
                auto selfCast = [&](uint32 first, char const* what)
                {
                    if (!Cast(c, bot, first, what))
                        return false;
                    LOG_INFO("module", "PREBUFF {} -> {}: {} ({})", bot->GetName(), bot->GetName(), what, Rank(c, first));
                    return true;
                };
                // arena / BG preparation: a Feral druid goes Cat Form (+ Prowl in the arena: in a BG the run to the fight
                // would be slowed) before the gates, a Restoration druid in the arena the same with druid.forms bit 2 (Tree
                // of Life comes once healing starts). Thorns first: the playerbots buff strategy would shift us out for it.
                Battleground* pbg = prep ? bot->GetBattleground() : nullptr;
                bool const arena = pbg && pbg->isArena();
                if (prep && (tab == 1 || (tab == 2 && arena && (uint32(Pm(c, PRM_DRUID_FORMS) + 0.5f) & 2u))))
                {
                    if (Rank(c, B_THORNS) && !bot->HasAura(Rank(c, B_THORNS)) && selfCast(B_THORNS, "prebuff thorns"))
                        return true;
                    if (bot->GetShapeshiftForm() != FORM_CAT)
                        return selfCast(B_CAT, "prebuff cat form");
                    if (arena && !bot->HasStealthAura())
                        return selfCast(B_PROWL, "prebuff prowl");
                    return false;
                }
                if (oppMelee && PreAura(c, B_THORNS, "prebuff thorns"))
                    return true;
                if (tab == 0 && Rank(c, B_MOONKIN) && !bot->HasAura(Rank(c, B_MOONKIN)) && selfCast(B_MOONKIN, "prebuff moonkin form"))
                    return true;
                if (tab == 2 && Rank(c, B_REJUV) && !bot->HasAura(Rank(c, B_REJUV), bot->GetGUID()) && selfCast(B_REJUV, "prebuff rejuvenation"))
                    return true;
                if (tab == 2 && Rank(c, B_TREE) && !bot->HasAura(Rank(c, B_TREE)) && selfCast(B_TREE, "prebuff tree of life"))
                    return true;
                return false;
            }
            case CLASS_PALADIN:
            {
                // ret.fable bit 32 (Ret R1): Sacred Shield inside the duel countdown (vs a Frost mage the Ret never cast
                // it: the rule asked for a melee on us). (the countdown Ctx has no param row)
                if (tab == 2 && !prep && Rank(c, PB_SACREDSHIELD) && !bot->HasAura(Rank(c, PB_SACREDSHIELD), bot->GetGUID()) &&
                    (uint32(PrmRow(bot->GetGUID().GetRawValue(), CLASS_PALADIN, tab)[PRM_RET_FABLE].load(std::memory_order_relaxed)) & 32u) != 0 &&
                    Cast(c, bot, PB_SACREDSHIELD, "prebuff sacred shield"))
                    return true;
                if (tab != 0)
                    return false;
                if (Rank(c, PB_SACREDSHIELD) && !bot->HasAura(Rank(c, PB_SACREDSHIELD), bot->GetGUID()) &&
                    Cast(c, bot, PB_SACREDSHIELD, "prebuff sacred shield"))
                    return true;
                if (PreAura(c, PB_SEAL_WISDOM, "prebuff seal of wisdom"))
                    return true;
                if (PreAura(c, 19746, "prebuff concentration aura"))
                    return true;
                return false;
            }
            case CLASS_ROGUE:
            {
                // s151: the body imbues Instant Poison for 3 s from ~1.4 s into the countdown, the fight opens with the rogue
                // still casting (Assa vs Ret: no stealth, no opener, the Ret was on us at 4.4 s). Stealth first, then our own
                // poison choice (Wound on the main hand, Crippling vs a caster) before the body gets to it.
                if ((!prep || msLeft <= 10000) && !bot->HasStealthAura() && Cast(c, bot, RG_STEALTH, "prebuff stealth"))
                    return true;
                return RoguePoisons(c, opp);
            }
            default:
                return false;
        }
    }

    bool Prebuff(Ctx& c, Player* opp) { return PrebuffSelf(c, opp, -1, nullptr); }

    // druid.forms bit 1: battleground in progress, out of combat (the brain is off there and the playerbots non-combat
    // strategies never shift, so a druid walked into the fight in caster form): with an enemy player within 60 yd and no
    // form, Moonkin / Cat / Tree of Life. true = the shift went out.
    bool DruidBgForm(Player* bot, Battleground* bg)
    {
        if (!bot->IsAlive() || bot->IsMounted() || bot->IsInCombat() || bot->GetShapeshiftForm() != FORM_NONE || bot->IsInWater() ||
            bot->HasUnitState(UNIT_STATE_LOST_CONTROL) || bot->GetVehicle() || bot->IsBeingTeleported() || Casting(bot))
            return false;
        uint8 tab = AiFactory::GetPlayerSpecTab(bot);
        std::atomic<float> const* pv = PrmRow(bot->GetGUID().GetRawValue(), CLASS_DRUID, tab);
        if (!(uint32(pv[PRM_DRUID_FORMS].load(std::memory_order_relaxed) + 0.5f) & 1u))
            return false;
        bool enemyNear = false;
        for (auto const& kv : bg->GetPlayers())
        {
            Player* p = kv.second;
            if (p && p->IsAlive() && p->GetBgTeamId() != bot->GetBgTeamId() && p->GetMap() == bot->GetMap() &&
                bot->GetExactDist(p) < 60.0f)
            {
                enemyNear = true;
                break;
            }
        }
        if (!enemyNear)
            return false;
        Ctx c;
        c.bot = bot;
        c.ai = GET_PLAYERBOT_AI(bot);  // was missing: Act() wrote through a null ai (live crashes 11-24 x3)
        if (!c.ai)
            return false;
        c.s = &StateOf(bot);
        c.now = getMSTime();
        c.world = true;
        c.pv = pv;
        uint32 first = tab == 0 ? B_MOONKIN : (tab == 1 ? B_CAT : B_TREE);
        if (!Rank(c, first))
            return false;
        return Cast(c, bot, first, tab == 0 ? "bg form (moonkin)" : (tab == 1 ? "bg form (cat)" : "bg form (tree of life)"));
    }
}  // namespace BrainImpl
