/*
 * mod-bot-tactics - PvP brain: profession perks in combat (switch core.prof_use, default 1).
 *
 *   Engineering gloves  Hyperspeed Accelerators (54758, +haste 12 s, 1 min) in the bot's burst window;
 *                       Hand-Mounted Pyro Rocket (54757, 45 s) as a ranged hit on a free target.
 *   Engineering boots   Nitro Boosts (55004, 3 min): a ranged / low-HP bot escapes a melee enemy (also in the Kite
 *                       state), a melee bot closes on a target that runs / kites away. Never while rooted.
 *   Frag Belt / Cobalt Frag Bomb (67890 / 67769): 3 s stun on the enemy attacking us / our healer, or on the kill
 *                       target when it is low. Bombs are allowed in duels (only potions are banned there).
 *   Herbalism Lifeblood (55503): a small heal when low and under attack.
 * Every use is an instant item cast, never while casting / mounted, at most one try per second, item cooldowns
 * respected. Hooked with one line in BrainImpl.h before the role tick (ProfTick).
 */

namespace BrainImpl
{
    enum : uint32
    {
        PF_HYPERSPEED = 54758,
        PF_ROCKET = 54757,
        PF_NITRO = 55004,
        PF_FRAG_BELT = 67890,
        PF_LIFEBLOOD = 55503,
        PF_BOMB_ITEM = 40771  // Cobalt Frag Bomb
    };

    std::mutex g_pfLock;
    std::unordered_map<uint64, uint32> g_pfTry;

    // an item with a use-enchant (engineering) in an equipment slot: the item, or nullptr when the enchant is not on it
    Item* PfEnchItem(Player* bot, uint8 slot, uint32 enchId)
    {
        Item* it = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
        if (!it)
            return nullptr;
        for (uint32 s = 0; s < MAX_ENCHANTMENT_SLOT; ++s)
            if (it->GetEnchantmentId(EnchantmentSlot(s)) == enchId)
                return it;
        return nullptr;
    }

    Item* PfBomb(Player* bot)
    {
        Item* found = nullptr;
        auto consider = [&](Item* it)
        {
            if (it && !found && it->GetEntry() == PF_BOMB_ITEM)
                found = it;
        };
        for (uint8 s = INVENTORY_SLOT_ITEM_START; s < INVENTORY_SLOT_ITEM_END; ++s)
            consider(bot->GetItemByPos(INVENTORY_SLOT_BAG_0, s));
        for (uint8 b = INVENTORY_SLOT_BAG_START; b < INVENTORY_SLOT_BAG_END && !found; ++b)
            if (Bag* bag = bot->GetBagByPos(b))
                for (uint32 j = 0; j < bag->GetBagSize(); ++j)
                    consider(bag->GetItemByPos(j));
        return found;
    }

    // the bot's burst window: a big offensive cooldown running, our CC on the target, or the target low
    bool PfBurst(Ctx& c, Player* tgt)
    {
        Player* bot = c.bot;
        static uint32 const burstAuras[] = {2825, 32182, 1719, 12472, 12042, 11129, 31884, 13750, 51690, 51271, 49206,
                                            19574, 3045, 16166, 51713, 47241, 34692, 63560, 2825, 12292, 31842};
        for (uint32 a : burstAuras)
            if (bot->HasAura(a))
                return true;
        CcWin w;
        if (OurCcWindow(c, w))
            return true;
        return Hp(tgt) <= 70.0f;
    }

    bool PfCastItem(Ctx& c, Unit* tgt, uint32 spell, Item* it, char const* what)
    {
        if (!it || c.bot->HasSpellCooldown(spell))
            return false;
        if (c.bot->CastSpell(tgt, spell, false, it) == SPELL_CAST_OK)
        {
            Act(c, what);
            return true;
        }
        return false;
    }

    // true = the tick is spent (a GCD-bound bomb); the off-GCD uses return false and the role goes on
    bool ProfTick(Ctx& c)
    {
        if (Pm(c, PRM_CORE_PROF_USE) < 0.5f)
            return false;
        Player* bot = c.bot;
        if (!bot->IsInCombat() || bot->IsMounted() || Casting(bot) || c.enemies.empty())
            return false;
        {
            std::lock_guard<std::mutex> lock(g_pfLock);
            uint32& last = g_pfTry[bot->GetGUID().GetRawValue()];
            if (c.now - last < 1000)
                return false;
            last = c.now;
        }
        Player* tgt = nullptr;
        if (Unit* v = bot->GetVictim())
            tgt = v->ToPlayer();
        if (!tgt && c.co && !c.co->kill.IsEmpty())
            tgt = ObjectAccessor::GetPlayer(*bot, c.co->kill);
        if (!tgt || !tgt->IsAlive() || DamageImmune(tgt))
            tgt = nullptr;
        float const hp = Hp(bot);
        bool const rooted = Rooted(bot);

        // nearest enemy melee on us
        Player* melee = nullptr;
        float meleeD = 100.0f;
        for (Player* e : c.enemies)
            if (!Controlled(e) && IsMeleeP(e) && (e->GetVictim() == bot || e->GetTarget() == bot->GetGUID()))
            {
                float d = Dist(bot, e);
                if (d < meleeD)
                {
                    melee = e;
                    meleeD = d;
                }
            }

        // Lifeblood: a small heal when low and hit
        if (hp < 45.0f && bot->HasSpell(PF_LIFEBLOOD) && !bot->HasSpellCooldown(PF_LIFEBLOOD) && (melee || hp < 30.0f))
            if (bot->CastSpell(bot, PF_LIFEBLOOD, false) == SPELL_CAST_OK)
                Act(c, "lifeblood");

        // Nitro Boosts: escape (ranged / healer / low HP) or close the gap (melee)
        // core.nitro_duel = 0 (R3): no Nitro Boosts in a duel. 5% of the uses backfire (46014: launched ~250 yd up for
        // ~9 s = out of the duel area, duel lost); until core.forced_move our next move order cut the launch short.
        if (!rooted && !(bot->duel && Pm(c, PRM_CORE_NITRO_DUEL) < 0.5f))
            if (Item* boots = PfEnchItem(bot, EQUIPMENT_SLOT_FEET, 3606))
            {
                bool const meleeBot = IsMeleeP(bot);
                bool go = false;
                // core.nitro_melee_escape = 0 (R3): a melee bot does not run from a melee - its low-HP "escape" use only
                // rolls the 5% backfire (46014 launches us out of the duel area; with core.forced_move the launch is no
                // longer cut short by our next move order: 3 of 24 duels lost that way in one cell)
                if (melee && meleeD < 12.0f && (!meleeBot || (hp < 35.0f && Pm(c, PRM_CORE_NITRO_MELEE_ESCAPE) > 0.5f)) && (hp < 70.0f || c.s->st == St::Kite))
                    go = true;
                else if (meleeBot && tgt && !Controlled(tgt) && !melee)
                {
                    float d = Dist(bot, tgt);
                    if (d > 18.0f && d < 45.0f && (tgt->isMoving() || !IsMeleeP(tgt)))
                        go = true;
                }
                if (go && PfCastItem(c, bot, PF_NITRO, boots, "nitro boosts"))
                    return false;
            }

        if (!tgt)
            return false;
        float const td = Dist(bot, tgt);

        // Hyperspeed Accelerators in the burst window (haste on every ability, the target in reach)
        if (td < 35.0f && PfBurst(c, tgt))
            if (Item* gl = PfEnchItem(bot, EQUIPMENT_SLOT_HANDS, 3604))
                PfCastItem(c, bot, PF_HYPERSPEED, gl, "hyperspeed accelerators (burst)");

        // Pyro Rocket as a free ranged hit (never into a breakable CC)
        if (td > 8.0f && td < 28.0f && !InBreakableCc(tgt) && !Controlled(tgt))
            if (Item* gl = PfEnchItem(bot, EQUIPMENT_SLOT_HANDS, 3603))
                if (PfCastItem(c, tgt, PF_ROCKET, gl, "pyro rocket"))
                    return false;

        // stun: Frag Belt, else a Cobalt Frag Bomb - not in arena (explosives banned there, ArenaBans.cpp; owner 11-24)
        if (!bot->InArena() && td > 3.0f && td < 28.0f && bot->IsWithinLOSInMap(tgt))
        {
            bool peel = melee && meleeD < 10.0f && !IsMeleeP(bot) && hp < 80.0f;
            bool finish = Hp(tgt) < 45.0f && PfBurst(c, tgt);
            Player* stunT = nullptr;
            if (peel && Dist(bot, melee) < 28.0f)
                stunT = melee;
            else if (finish)
                stunT = tgt;
            if (stunT && !stunT->HasAuraType(SPELL_AURA_MOD_STUN) && !Controlled(stunT) && !InBreakableCc(stunT) &&
                !DamageImmune(stunT) && !stunT->HasAuraType(SPELL_AURA_SCHOOL_IMMUNITY))
            {
                if (Item* belt = PfEnchItem(bot, EQUIPMENT_SLOT_WAIST, 3601))
                    if (PfCastItem(c, stunT, PF_FRAG_BELT, belt, "frag belt (stun)"))
                        return true;
                if (Item* bomb = PfBomb(bot))
                {
                    ItemTemplate const* p = bomb->GetTemplate();
                    for (uint8 i = 0; i < MAX_ITEM_PROTO_SPELLS; ++i)
                        if (p->Spells[i].SpellId > 0 && p->Spells[i].SpellTrigger == ITEM_SPELLTRIGGER_ON_USE)
                        {
                            if (PfCastItem(c, stunT, uint32(p->Spells[i].SpellId), bomb, "cobalt frag bomb (stun)"))
                                return true;
                            break;
                        }
                }
            }
        }
        return false;
    }
}
