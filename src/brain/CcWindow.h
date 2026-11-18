/*
 * mod-bot-tactics - PvP brain: the window of our own crowd control (shared by every role).
 *
 * Owner feedback (live12, 2026-11-17): a warlock feared him and then did nothing until the fear ended; a warrior used
 * Intimidating Shout and stood still the same way. Our damage target drops out of DamageTarget while it is in our
 * breakable CC (Fear, Intimidating Shout, Psychic Scream, Howl of Terror, Blind, Gouge, Sap, Polymorph, Hex,
 * Repentance, Hungering Cold, Scatter Shot, Freezing Trap, Seduction ...), so in a 1v1 the bot had no target at all.
 * A player uses that time:
 *   - First Aid: a bandage (8 s channel, Recently Bandaged 60 s) when nothing can hit us,
 *   - a self heal that finishes inside the window, re-buffs (the countdown prebuff list),
 *   - position: a melee stays on (behind) the target, a caster makes distance from a melee and stays in range,
 *   - the end of the window: casters start their rotation ~1.2 s before the CC ends (the cast lands as it ends), melee
 *     0.3 s before (on the target the moment it breaks); warlocks time their own hits (SpecWarlockAffliction.h),
 *   - a low target (cc.finish_hp) is killed through the CC.
 * CcHitThrough (role ticks) lets InBreakableCc ignore our CC on the target for that one tick (finish / window end).
 * Keys: cc.window (0 = off, the old idle), cc.finish_hp, cc.cast_lead_ms, cc.melee_lead_ms.
 */

namespace BrainImpl
{
    bool Prebuff(Ctx& c, Player* opp);  // brain/Prebuff.h

    enum : uint32
    {
        CC_RECENTLY_BANDAGED = 11196
    };

    struct CcWin
    {
        Player* t = nullptr;
        int32 leftMs = 0;  // our CC's duration left
        int32 endMs = 0;   // expected end (a fear also ends when our DoTs drain its damage pool)
    };

    // a unit we control (pet, totem, guardian) or we
    bool CcOurs(Ctx& c, ObjectGuid caster)
    {
        if (caster == c.bot->GetGUID())
            return true;
        if (Unit* u = ObjectAccessor::GetUnit(*c.bot, caster))
            return u->GetOwnerGUID() == c.bot->GetGUID() || u->GetCreatorGUID() == c.bot->GetGUID();
        return false;
    }

    bool CcBreakable(SpellInfo const* si)
    {
        return BtPvp::BreaksOnDamage(si) && (BtPvp::IsCcSpell(si) || si->HasAura(SPELL_AURA_MOD_FEAR) ||
                                             si->HasAura(SPELL_AURA_MOD_CONFUSE) || si->HasAura(SPELL_AURA_MOD_STUN));
    }

    // Our breakable CC on the lone enemy (1v1) or on the kill target, with no one else's breakable CC on it.
    bool OurCcWindow(Ctx& c, CcWin& w)
    {
        if (Pm(c, PRM_CC_WINDOW) < 0.5f)
            return false;
        Player* bot = c.bot;
        Player* kill = c.co->kill ? ObjectAccessor::FindPlayer(c.co->kill) : nullptr;
        for (Player* e : c.enemies)
        {
            if ((c.enemies.size() > 1 && e != kill) || !e->IsAlive() || DamageImmune(e))
                continue;
            int32 ours = 0;
            bool other = false;
            AuraEffect const* fear = nullptr;
            for (auto const& kv : e->GetAppliedAuras())
            {
                if (kv.second->IsPositive())
                    continue;
                Aura const* a = kv.second->GetBase();
                if (!CcBreakable(a->GetSpellInfo()))
                    continue;
                if (!CcOurs(c, a->GetCasterGUID()))
                {
                    other = true;
                    break;
                }
                ours = std::max(ours, a->GetDuration());
                for (uint8 i = 0; i < MAX_SPELL_EFFECTS; ++i)
                    if (AuraEffect const* eff = a->GetEffect(i))
                        if (eff->GetAuraType() == SPELL_AURA_MOD_FEAR)
                            fear = eff;
            }
            if (other || ours <= 0)
                continue;
            w.t = e;
            w.leftMs = ours;
            w.endMs = ours;
            // a fear breaks once its damage pool is gone: our DoT ticks drain it
            if (fear && fear->GetSpellInfo()->ProcFlags && !(fear->GetSpellInfo()->AuraInterruptFlags & AURA_INTERRUPT_FLAG_TAKE_DAMAGE))
            {
                float dps = 0.0f;
                for (AuraType at : {SPELL_AURA_PERIODIC_DAMAGE, SPELL_AURA_PERIODIC_LEECH})
                    for (AuraEffect const* eff : e->GetAuraEffectsByType(at))
                        if (CcOurs(c, eff->GetCasterGUID()) && eff->GetAmplitude() > 0)
                            dps += float(std::max<int32>(0, eff->GetAmount())) * 1000.0f / float(eff->GetAmplitude());
                if (dps > 1.0f)
                    w.endMs = std::min(w.endMs, int32(float(std::max<int32>(0, fear->GetAmount())) * 1000.0f / (dps * 1.2f)));
            }
            return true;
        }
        return false;
    }

    // the unit our CC is on that this tick may hit anyway: a low target, or the window about to end. leadMs 0 = never
    // for the window end (the spec times its hits itself).
    Unit* CcHitTarget(Ctx& c, int32 leadMs)
    {
        CcWin w;
        if (!OurCcWindow(c, w))
            return nullptr;
        if (Hp(w.t) < Pm(c, PRM_CC_FINISH_HP))
            return w.t;
        if (leadMs > 0 && w.endMs <= leadMs)
            return w.t;
        return nullptr;
    }

    // RAII: InBreakableCc ignores our CC on that unit during one role tick
    struct CcHitThrough
    {
        CcHitThrough(Ctx& c, int32 leadMs) { g_ccHitThrough = CcHitTarget(c, leadMs); }
        ~CcHitThrough() { g_ccHitThrough = nullptr; }
    };

    // the best bandage in the bags our First Aid can use
    Item* CcBandage(Player* bot)
    {
        if (!bot->HasSkill(SKILL_FIRST_AID))
            return nullptr;
        uint16 skill = bot->GetSkillValue(SKILL_FIRST_AID);
        Item* best = nullptr;
        uint32 bestRank = 0;
        auto consider = [&](Item* it)
        {
            if (!it)
                return;
            ItemTemplate const* p = it->GetTemplate();
            if (p->Class != ITEM_CLASS_CONSUMABLE || p->SubClass != ITEM_SUBCLASS_BANDAGE || p->RequiredLevel > bot->GetLevel() ||
                (p->RequiredSkill == SKILL_FIRST_AID && p->RequiredSkillRank > skill))
                return;
            if (!best || p->RequiredSkillRank > bestRank)
            {
                best = it;
                bestRank = p->RequiredSkillRank;
            }
        };
        for (uint8 s = INVENTORY_SLOT_ITEM_START; s < INVENTORY_SLOT_ITEM_END; ++s)
            consider(bot->GetItemByPos(INVENTORY_SLOT_BAG_0, s));
        for (uint8 b = INVENTORY_SLOT_BAG_START; b < INVENTORY_SLOT_BAG_END; ++b)
            if (Bag* bag = bot->GetBagByPos(b))
                for (uint32 j = 0; j < bag->GetBagSize(); ++j)
                    consider(bag->GetItemByPos(j));
        return best;
    }

    // a bandage on ourselves (a channel: we stop first). true = it started.
    bool CcUseBandage(Ctx& c, char const* what)
    {
        Player* bot = c.bot;
        if (bot->duel && Pm(c, PRM_CORE_NO_DUEL_POTIONS) > 0.5f)  // hotfix 2026-11-18: no bandage in a duel
            return false;
        if (bot->HasAura(CC_RECENTLY_BANDAGED) || Casting(bot) || bot->IsMounted())
            return false;
        Item* it = CcBandage(bot);
        if (!it)
            return false;
        ItemTemplate const* p = it->GetTemplate();
        for (uint8 i = 0; i < MAX_ITEM_PROTO_SPELLS; ++i)
        {
            if (p->Spells[i].SpellId <= 0 || p->Spells[i].SpellTrigger != ITEM_SPELLTRIGGER_ON_USE)
                continue;
            if (bot->HasSpellCooldown(p->Spells[i].SpellId))
                return false;
            if (MovingNow(bot))
                StopMove(c);
            if (bot->CastSpell(bot, p->Spells[i].SpellId, false, it) == SPELL_CAST_OK)
            {
                Act(c, what);
                return true;
            }
            return false;
        }
        return false;
    }

    // a self heal of the class that finishes inside the window (hybrids)
    bool CcSelfHeal(Ctx& c, int32 windowMs)
    {
        Player* bot = c.bot;
        uint32 heal = 0;
        switch (bot->getClass())
        {
            case CLASS_PALADIN: heal = 19750; break;                                  // Flash of Light
            case CLASS_SHAMAN: heal = 8004; break;                                    // Lesser Healing Wave
            case CLASS_PRIEST: heal = bot->HasAura(15473) ? 0 : 2061; break;          // Flash Heal (not in Shadowform)
            case CLASS_DRUID: heal = bot->GetShapeshiftForm() == FORM_NONE ? 8936 : 0; break;  // Regrowth, caster form only
            default: break;
        }
        if (!heal || !Rank(c, heal))
            return false;
        SpellInfo const* si = sSpellMgr->GetSpellInfo(Rank(c, heal));
        if (!si || int32(si->CalcCastTime(bot)) + 300 > windowMs)
            return false;
        return Cast(c, bot, heal, "self heal (cc window)");
    }

    // The window itself, from a role tick that has no damage target. true = acted / moving.
    bool CcWindowTick(Ctx& c, bool melee)
    {
        CcWin w;
        if (!OurCcWindow(c, w))
            return false;
        Player* bot = c.bot;
        Player* t = w.t;
        if (Casting(bot))
            return true;
        // nothing else can hit us: every enemy in CC / control
        bool safe = true;
        for (Player* e : c.enemies)
            if (!Controlled(e) && !InBreakableCc(e) && Dist(bot, e) < 40.0f)
                safe = false;
        float hp = Hp(bot);
        if (safe && w.endMs >= 2500 && (hp < 75.0f || (hp < 90.0f && w.endMs >= 6000)) && CcUseBandage(c, "bandage (cc window)"))
            return true;
        if (safe && hp < 60.0f && CcSelfHeal(c, w.endMs))
            return true;
        if (w.endMs >= 1600 && Prebuff(c, t))
            return true;
        float d = Dist(bot, t);
        if (melee)
        {
            // on the target the moment it breaks: next to it, behind it when it stands still
            float x = t->GetPositionX(), y = t->GetPositionY(), z = t->GetPositionZ();
            if (!t->HasAuraType(SPELL_AURA_MOD_FEAR) && !MovingNow(t))
            {
                float a = t->GetOrientation() + float(M_PI);
                float bx = x + std::cos(a) * 2.0f, by = y + std::sin(a) * 2.0f, bz;
                if (PointOk(bot, bx, by, bz) && (bot->GetDistance2d(bx, by) > 1.5f))
                {
                    MoveTo(c, bx, by, bz, "cc window: behind the target");
                    return true;
                }
            }
            if (d > 4.0f)
            {
                MoveTo(c, x, y, z, "cc window: stay on the target");
                return true;
            }
        }
        else
        {
            if (d > 34.0f || !Los(bot, t))
            {
                MoveTo(c, t->GetPositionX(), t->GetPositionY(), t->GetPositionZ(), "cc window: to range");
                return true;
            }
            float x, y, z;
            if (IsMeleeP(t) && d < 15.0f && w.endMs > 1000 && !Rooted(bot) &&
                AwayPoint(c, t, 8.0f, c.healer && c.healer != bot ? c.healer : nullptr, x, y, z))
            {
                MoveTo(c, x, y, z, "cc window: make distance");
                return true;
            }
        }
        if (MovingNow(bot) && c.s->moving)
            StopMove(c);
        return false;
    }
}  // namespace BrainImpl
