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
                if (oppMelee && PreAura(c, B_THORNS, "prebuff thorns"))
                    return true;
                if (tab == 0 && PreAura(c, B_MOONKIN, "prebuff moonkin form"))
                    return true;
                if (tab == 2 && Rank(c, B_REJUV) && !bot->HasAura(Rank(c, B_REJUV), bot->GetGUID()) &&
                    Cast(c, bot, B_REJUV, "prebuff rejuvenation"))
                    return true;
                if (tab == 2 && PreAura(c, B_TREE, "prebuff tree of life"))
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
}  // namespace BrainImpl
