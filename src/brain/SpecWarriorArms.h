/*
 * mod-bot-tactics - PvP brain: Arms warrior = MELEE role + KIT_ARMS + this rotation.
 * Mortal Strike on cooldown at the highest known rank (playerbots casts it ~1.5/min, half rank 1), Overpower on
 * every proc, Rend kept up (Taste for Blood), Execute < 20%, Heroic Strike as rage dump, Sweeping Strikes with two
 * enemies in reach, Disarm vs a bursting / healer-training melee, Bloodrage for rage.
 */

namespace BrainImpl
{
    // Arms R1 (FABLE_ARMS_R1.md): Sudden Death proc buff; rogue Evasion (every melee ability but Overpower is dodged)
    uint32 const ARMS_SUDDEN_DEATH_BUFF = 52437;
    bool ArmsEvading(Unit* u) { return u->HasAura(5277) || u->HasAura(26669); }

    // arms.shatter_swap: an enemy sits in Divine Shield / Ice Block (>= 3 s left, in reach) and Shattering Throw is ready,
    // but CastM never swaps for it out of berserker stance (25 rage > the 10 a swap keeps) and Bloodrage is not pressed
    // without a target. Battle stance + Bloodrage (10 + 20 rage), the stance is held for the throw.
    void ArmsShatterPrep(Ctx& c)
    {
        Player* bot = c.bot;
        uint32 st = Rank(c, W_SHATTER);
        if (!st || bot->HasSpellCooldown(st))
            return;
        uint32 form = bot->GetShapeshiftForm();
        for (Player* e : c.enemies)
        {
            Aura* imm = e->GetAura(A_DIVINE_SHIELD);
            if (!imm)
                imm = e->GetAura(A_ICE_BLOCK);
            if (!imm || imm->GetDuration() < 3000 || Dist(bot, e) > 28.0f || !Los(bot, e))
                continue;
            bool bloodrage = bot->HasSpell(W_BLOODRAGE) && !bot->HasSpellCooldown(W_BLOODRAGE);
            if (form == FORM_BATTLESTANCE)
            {
                if (bot->GetPower(POWER_RAGE) < 250 && bloodrage)
                    Cast(c, bot, W_BLOODRAGE, "bloodrage (for shattering throw)");
            }
            else if (bloodrage && c.now - c.s->lastStanceMs > 1200 && (!StanceHeld(c) || c.s->stanceFor == st) &&
                     bot->HasSpell(W_BATTLE) && bot->CastSpell(bot, W_BATTLE, false) == SPELL_CAST_OK)
            {
                c.s->lastStanceMs = c.now;
                c.s->stanceFor = st;
                c.s->stanceForUntil = c.now + 3000;
                Act(c, "battle stance (for shattering throw)");
                Cast(c, bot, W_BLOODRAGE, "bloodrage (for shattering throw)");
            }
            return;
        }
    }

    // arms.reflect (R3) -------------------------------------------------------------------------------------------------
    // Spell Reflection (23920: 15 rage, 10 s cooldown, off the global cooldown, battle / defensive stance) needs a shield.
    // Retail 3.3.5 Arms carries a one-hander + shield and presses a macro: equip both, cast (Warcraft Tavern, Arms PvP
    // rotation page, "Spell Reflect Macro"). Core rules (PlayerStorage.cpp): a weapon equipped in combat starts the 1.5 s
    // global cooldown (spell 6119) and a 1.5 s weapon-change timer; the shield and the off-GCD Spell Reflection go out in
    // the same tick. So one reflect costs two global cooldowns (in, back) and a few seconds of one-hand damage - it is
    // spent on a CC cast at us, and on a nuke only while we cannot hit anyway (target out of reach) or are below 60%.
    // Bit 1 = use it; bit 2 = put a one-hander + shield (51521 / 51533, the 264 PvP pieces) into the bags when they are
    // missing (the bench clears spare gear; on live this belongs into the loadout). EXPERIMENTAL: the bench's gear pin and
    // bag cleanup and the playerbots equip-upgrade action do not know about the swap.
    bool ArmsShieldOn(Player* bot)
    {
        Item* oh = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_OFFHAND);
        return oh && oh->GetTemplate()->InventoryType == INVTYPE_SHIELD;
    }

    // best usable piece in the bags: kind 0 = one-hand weapon, 1 = shield, 2 = two-hand weapon
    Item* ArmsBagGear(Player* bot, int kind)
    {
        Item* best = nullptr;
        auto consider = [&](Item* it)
        {
            if (!it)
                return;
            ItemTemplate const* p = it->GetTemplate();
            bool ok = kind == 1 ? (p->Class == ITEM_CLASS_ARMOR && p->InventoryType == INVTYPE_SHIELD)
                    : kind == 0 ? (p->Class == ITEM_CLASS_WEAPON && (p->InventoryType == INVTYPE_WEAPON || p->InventoryType == INVTYPE_WEAPONMAINHAND))
                                : (p->Class == ITEM_CLASS_WEAPON && p->InventoryType == INVTYPE_2HWEAPON &&
                                   p->SubClass != ITEM_SUBCLASS_WEAPON_FISHING_POLE);
            if (!ok || it->IsBroken() || bot->CanUseItem(it) != EQUIP_ERR_OK)
                return;
            if (!best || p->ItemLevel > best->GetTemplate()->ItemLevel)
                best = it;
        };
        for (uint8 i = INVENTORY_SLOT_ITEM_START; i < INVENTORY_SLOT_ITEM_END; ++i)
            consider(bot->GetItemByPos(INVENTORY_SLOT_BAG_0, i));
        for (uint8 b = INVENTORY_SLOT_BAG_START; b < INVENTORY_SLOT_BAG_END; ++b)
            if (Bag* bag = bot->GetBagByPos(b))
                for (uint32 j = 0; j < bag->GetBagSize(); ++j)
                    consider(bag->GetItemByPos(uint8(j)));
        return best;
    }

    bool ArmsEquipShield(Ctx& c)
    {
        Player* bot = c.bot;
        Item* mh = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_MAINHAND);
        if (!mh || mh->GetTemplate()->InventoryType != INVTYPE_2HWEAPON)
            return false;
        Item* one = ArmsBagGear(bot, 0);
        Item* sh = ArmsBagGear(bot, 1);
        if (!one || !sh)
            return false;
        uint16 const mhPos = (uint16(INVENTORY_SLOT_BAG_0) << 8) | EQUIPMENT_SLOT_MAINHAND;
        uint16 const ohPos = (uint16(INVENTORY_SLOT_BAG_0) << 8) | EQUIPMENT_SLOT_OFFHAND;
        ObjectGuid const twoH = mh->GetGUID();
        bot->SwapItem(one->GetPos(), mhPos);
        if (bot->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_MAINHAND) != one)
            return false;
        c.s->armsTwoH = twoH;
        c.s->armsShieldMs = c.now;
        bot->SwapItem(sh->GetPos(), ohPos);
        Act(c, "equip one-hander + shield");
        return ArmsShieldOn(bot);
    }

    bool ArmsEquipTwoH(Ctx& c)
    {
        Player* bot = c.bot;
        Item* two = bot->GetItemByGuid(c.s->armsTwoH);
        if (two && two->IsEquipped())
        {
            c.s->armsTwoH.Clear();
            return true;
        }
        if (!two)
            two = ArmsBagGear(bot, 2);
        // (bit 2, bench: the bag cleanup between rounds destroyed the two-hander of a warrior that ended a duel with the
        // shield on - r3b lane 4 fought seven duels unarmed. Out of combat a new one of the same entry is taken.)
        if (!two && ((uint32(Pm(c, PRM_ARMS_REFLECT)) & 2u) || (ArmsDefBits(c) & AD_KIT)) && c.s->armsTwoHEntry && !bot->IsInCombat() && bot->AddItem(c.s->armsTwoHEntry, 1))
            two = ArmsBagGear(bot, 2);
        if (!two)
        {
            c.s->armsTwoH.Clear();
            return false;
        }
        if (Item* oh = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_OFFHAND))
        {
            ItemPosCountVec dest;
            if (bot->CanStoreItem(NULL_BAG, NULL_SLOT, dest, oh, false) != EQUIP_ERR_OK)
                return false;
            bot->RemoveItem(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_OFFHAND, true);
            bot->StoreItem(dest, oh, true);
        }
        bot->SwapItem(two->GetPos(), (uint16(INVENTORY_SLOT_BAG_0) << 8) | EQUIPMENT_SLOT_MAINHAND);
        if (bot->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_MAINHAND) != two)
            return false;
        c.s->armsTwoH.Clear();
        c.s->armsShieldMs = c.now;
        Act(c, "equip two-hander");
        return true;
    }

    void ArmsReflect(Ctx& c, Player* t)
    {
        uint32 const bits = uint32(Pm(c, PRM_ARMS_REFLECT));
        Player* bot = c.bot;
        BotState& s = *c.s;
        if (!(bits & 1u) || s.tab != 0)
            return;
        uint32 const sr = Rank(c, 23920);
        if (!sr)
            return;
        Item* mh = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_MAINHAND);
        bool const twoHOn = mh && mh->GetTemplate()->InventoryType == INVTYPE_2HWEAPON;
        bool const shieldOn = ArmsShieldOn(bot);
        bool const up = bot->HasAura(sr);
        bool const free = !bot->HasUnitState(UNIT_STATE_STUNNED) && !Casting(bot) && !bot->HasAura(A_BLADESTORM);
        // the kit (bit 2), checked every 3 s
        if ((bits & 2u) && bot->GetLevel() >= 80 && twoHOn && c.now - s.armsKitMs > 3000)
        {
            s.armsKitMs = c.now;
            if (!ArmsBagGear(bot, 1))
                bot->AddItem(51533, 1);
            if (!ArmsBagGear(bot, 0))
                bot->AddItem(51521, 1);
        }
        if (twoHOn)
            s.armsTwoHEntry = mh->GetEntry();
        // the two-hander is off although we are not in a swap of ours (gear changed under us between duels): put it back
        else if (!s.armsTwoH && s.armsTwoHEntry && free && c.now - s.armsShieldMs > 1600 && !up && !bot->HasAura(871))
        {
            ArmsEquipTwoH(c);
            return;
        }
        // back to the two-hander once the reflect is used up / over (always out of combat)
        if (!twoHOn && s.armsTwoH)
        {
            if (free && c.now - s.armsShieldMs > 1600 && (!up || !bot->IsInCombat()) && !bot->HasAura(871))
                ArmsEquipTwoH(c);
            if (!shieldOn)
                return;
        }
        if (up || !free || bot->HasSpellCooldown(sr) || bot->GetPower(POWER_RAGE) < 150 || (!shieldOn && !twoHOn) ||
            (!shieldOn && c.now - s.armsShieldMs < 1600))
            return;
        for (Player* e : c.enemies)
        {
            Spell* sp = e->GetCurrentSpell(CURRENT_GENERIC_SPELL);
            if (!sp || sp->getState() != SPELL_STATE_PREPARING || sp->m_targets.GetUnitTarget() != bot)
                continue;
            SpellInfo const* si = sp->GetSpellInfo();
            // what the core reflects (Spell.cpp m_canReflect)
            if (si->DmgClass != SPELL_DAMAGE_CLASS_MAGIC || si->HasAttribute(SPELL_ATTR0_IS_ABILITY) || si->HasAttribute(SPELL_ATTR1_NO_REFLECTION) ||
                si->HasAttribute(SPELL_ATTR0_NO_IMMUNITIES) || si->IsPositive())
                continue;
            int32 const left = sp->GetCastTimeRemaining();
            if (sp->GetCastTime() < 800 || left > 1000 || left < 100)
                continue;
            bool const cc = BtPvp::IsCcSpell(si);
            bool const idle = !t || !bot->IsWithinMeleeRange(t) || Rooted(bot);
            // (a nuke is reflected only while we cannot hit anyway: vs a Disc priest in melee every Mind Blast - real or
            // faked - cost two global cooldowns)
            if (!cc && !idle)
                continue;
            // the stance first (battle / defensive): r3b replays had the shield put on in berserker stance with the swap
            // still blocked - no reflect, two global cooldowns gone
            if (!StanceFor(c, sr))
                return;
            if (!shieldOn && !ArmsEquipShield(c))
                return;
            if (CastM(c, bot, 23920, cc ? "spell reflection (cc)" : "spell reflection"))
                return;
        }
    }

    // arms.def (DEF_FERAL_WARRIOR_R1.md) ------------------------------------------------------------------------------
    // Owner 2026-11-26: "when he's on low HP he can charge back to his healer". FERAL_WARRIOR_CHECK.md: Arms never cast
    // Shield Wall / Spell Reflection, never went Defensive Stance, popped Recklessness (+20% damage taken) on contact and
    // died a median 18 s after first going below 60%. Retail 3.3.5: Intervene (3411, 8-25 yd to a party member, Defensive
    // Stance - Warbringer lifts it -, takes the next attack on it) back to the healer; Defensive Stance (-10% damage taken);
    // Shield Wall (871, -60% for 12 s, Defensive Stance + a shield: the one-hander + shield macro, like Spell Reflection).
    // Bits (RoleMelee.h AD_*): 1 Recklessness guard (RoleMelee burst loop); 2 Intervene; 4 Defensive Stance hold; 8 Shield
    // Wall; 16 one-hander + shield into the bags (bench kit; on live a loadout matter).
    bool ArmsDefAttacked(Ctx& c)
    {
        Player* bot = c.bot;
        for (Player* e : c.enemies)
            if (!Controlled(e) && !InBreakableCc(e) && (e->GetVictim() == bot || e->GetTarget() == bot->GetGUID()) &&
                Dist(e, bot) < (IsMeleeP(e) ? 8.0f : 36.0f))
                return true;
        return false;
    }

    // true = acted (owns the tick)
    bool ArmsDef(Ctx& c, Player* t)
    {
        uint32 const bits = ArmsDefBits(c);
        if (!bits)
            return false;
        Player* bot = c.bot;
        BotState& s = *c.s;
        Item* mh = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_MAINHAND);
        bool const twoHOn = mh && mh->GetTemplate()->InventoryType == INVTYPE_2HWEAPON;
        bool const free = !bot->HasUnitState(UNIT_STATE_STUNNED) && !Casting(bot) && !bot->HasAura(A_BLADESTORM);
        if (twoHOn)
            s.armsTwoHEntry = mh->GetEntry();
        // 16: the kit, checked every 3 s (shared timer with arms.reflect bit 2)
        if ((bits & AD_KIT) && bot->GetLevel() >= 80 && twoHOn && c.now - s.armsKitMs > 3000)
        {
            s.armsKitMs = c.now;
            if (!ArmsBagGear(bot, 1))
                bot->AddItem(51533, 1);
            if (!ArmsBagGear(bot, 0))
                bot->AddItem(51521, 1);
        }
        // the two-hander back once Shield Wall is over (ArmsReflect does it when arms.reflect is on)
        if (!(uint32(Pm(c, PRM_ARMS_REFLECT)) & 1u) && !twoHOn && s.armsTwoH && free && c.now - s.armsShieldMs > 1600 &&
            !bot->HasAura(871) && !bot->HasAura(23920))
        {
            ArmsEquipTwoH(c);
            return false;
        }
        if (!free || Controlled(bot) || !bot->IsInCombat())
            return false;
        float const hp = Hp(bot);
        float const defHp = Pm(c, PRM_ARMS_DEF_HP);
        bool const attacked = ArmsDefAttacked(c);
        bool const kill = t && Hp(t) < 20.0f && !DamageImmune(t) && bot->IsWithinMeleeRange(t);
        // 4: Defensive Stance while low and attacked (held up to def_hp + 15, 3 s after the last attack; not to finish)
        if (bits & AD_DEFSTANCE)
        {
            bool const held = s.armsDefUntil && c.now < s.armsDefUntil;
            if (kill)
                s.armsDefUntil = 0;
            else if (attacked && hp < (held ? defHp + 15.0f : defHp))
                s.armsDefUntil = c.now + 3000;
            if (s.armsDefUntil && c.now < s.armsDefUntil && bot->GetShapeshiftForm() != FORM_DEFENSIVESTANCE &&
                c.now - s.lastStanceMs > 1200 && bot->HasSpell(W_DEFSTANCE) && bot->CastSpell(bot, W_DEFSTANCE, false) == SPELL_CAST_OK)
            {
                s.lastStanceMs = c.now;
                s.stanceFor = 0;
                Act(c, "adef: defensive stance (low)");
            }
        }
        // 8: Shield Wall (Defensive Stance + one-hander and shield)
        if ((bits & AD_WALL) && attacked && hp < Pm(c, PRM_ARMS_DEF_WALL_HP) && !kill)
        {
            uint32 const sw = Rank(c, 871);
            bool const shieldOn = ArmsShieldOn(bot);
            if (sw && !bot->HasSpellCooldown(sw) && !bot->HasAura(sw) &&
                (shieldOn || (twoHOn && ArmsBagGear(bot, 0) && ArmsBagGear(bot, 1))))
            {
                if (!StanceFor(c, sw))
                    return false;
                if (!shieldOn)
                {
                    if (c.now - s.armsShieldMs < 1600)
                        return false;
                    if (!ArmsEquipShield(c))
                        return false;
                }
                if (CastM(c, bot, 871, "adef: shield wall"))
                    return true;
                return false;
            }
        }
        // 2: Intervene back to our healer (else a teammate) 8-25 yd away
        if ((bits & AD_INTERVENE) && attacked && hp < defHp && !kill && !Rooted(bot))
        {
            Player* to = nullptr;
            auto ok = [&](Player* a)
            {
                if (!a || a == bot || !a->IsAlive())
                    return false;
                float d = Dist(bot, a);
                return d > 8.5f && d < 24.5f && Los(bot, a);
            };
            if (ok(c.healer))
                to = c.healer;
            else
                for (Player* a : c.allies)
                    if (ok(a) && (!to || Hp(a) > Hp(to)))
                        to = a;
            if (to && CastM(c, to, W_INTERVENE, to == c.healer ? "adef: intervene (to healer)" : "adef: intervene (to teammate)"))
            {
                if (bits & AD_DEFSTANCE)
                    s.armsDefUntil = c.now + 3000;
                return true;
            }
        }
        return false;
    }

    bool ArmsMaintain(Ctx& c, Player* t)
    {
        Player* bot = c.bot;
        c.s->armsVsCaster = t ? !IsMeleeP(t) : (c.enemies.size() == 1 && !IsMeleeP(c.enemies[0]));
        ArmsReflect(c, t);
        if (ArmsDef(c, t))
            return true;
        if (Pm(c, PRM_ARMS_SHATTER_SWAP) >= 0.5f)
            ArmsShatterPrep(c);
        // a stance is always needed (prep may leave us in none / defensive): battle
        uint32 form = bot->GetShapeshiftForm();
        if (form != FORM_BATTLESTANCE && form != FORM_BERSERKERSTANCE && c.now - c.s->lastStanceMs > 1200 &&
            !StanceHeld(c) && !ArmsDefHeld(c) && bot->HasSpell(W_BATTLE) && bot->CastSpell(bot, W_BATTLE, false) == SPELL_CAST_OK)
        {
            c.s->lastStanceMs = c.now;
            Act(c, "battle stance");
        }
        // back to battle stance (Overpower / Charge) a while after a berserker-only spell
        if (form == FORM_BERSERKERSTANCE && c.now - c.s->lastStanceMs > uint32(Pm(c, PRM_ARMS_BATTLE_BACK_MS)) &&
            !StanceHeld(c) && bot->GetPower(POWER_RAGE) <= uint32(Pm(c, PRM_ARMS_BATTLE_BACK_RAGE) * 10.0f) &&
            bot->CastSpell(bot, W_BATTLE, false) == SPELL_CAST_OK)
        {
            c.s->lastStanceMs = c.now;
            Act(c, "battle stance (back)");
        }
        // arms.stance_keep: Disarm is cast from defensive stance (-10% damage done, no Overpower) - back to battle at once
        if (form == FORM_DEFENSIVESTANCE && Pm(c, PRM_ARMS_STANCE_KEEP) >= 0.5f && c.now - c.s->lastStanceMs > 1200 && !StanceHeld(c) && !ArmsDefHeld(c) &&
            bot->HasSpell(W_BATTLE) && bot->CastSpell(bot, W_BATTLE, false) == SPELL_CAST_OK)
        {
            c.s->lastStanceMs = c.now;
            Act(c, "battle stance (from defensive)");
        }
        uint32 shout = Rank(c, W_BATTLESHOUT);
        // (R3: a hold of Battle Shout / Retaliation until after the first Mortal Strike was tried as arms.r3 bit 128 and
        // taken out again - the freed global cooldown went to Hamstring / Piercing Howl on the stunned target, the shout
        // came 5 s later instead: r3c cells with it 6 of 47 vs an Unholy DK and 2 of 44 vs Disc, without it 10 of 46
        // and 10 of 46. The shout before contact overlaps the Charge / Intercept flight and is needed anyway.)
        if (shout && !HasMightBlessing(bot) && !bot->HasAura(shout) && !bot->HasAura(47436) && !bot->HasAura(469) && !bot->HasAura(47440) &&
            Cast(c, bot, W_BATTLESHOUT, "battle shout"))
            return true;
        if (t && bot->GetPower(POWER_RAGE) < uint32(Pm(c, PRM_ARMS_BLOODRAGE_RAGE) * 10.0f) && Hp(bot) > Pm(c, PRM_ARMS_BLOODRAGE_HP) &&
            Cast(c, bot, W_BLOODRAGE, "bloodrage"))
            return false;  // off-GCD
        return false;
    }

    bool ArmsTricks(Ctx& c, Player* t, bool killWindow)
    {
        Player* bot = c.bot;
        // Disarm an enemy melee that is bursting or training our healer (not a DK / Ret in an immunity)
        for (Player* e : c.enemies)
        {
            if (!IsMeleeP(e) || Controlled(e) || PhysImmune(e) || !bot->IsWithinMeleeRange(e) ||
                e->HasAuraType(SPELL_AURA_MOD_DISARM) || e->HasAura(A_BLADESTORM))
                continue;
            // arms.dodge_play bit 2: Disarm is a melee ability - Evasion dodges it (1 min cooldown gone)
            if ((uint32(Pm(c, PRM_ARMS_DODGE_PLAY)) & 2u) && ArmsEvading(e))
                continue;
            bool burst = e->HasAura(1719) || e->HasAura(R_AVENGING) || e->HasAura(51271) || e->HasAura(12292) ||
                         e->HasAura(13750) || e->HasAura(49016);
            bool onHealer = c.healer && c.healer != bot && Dist(e, c.healer) <= 5.0f && Hp(c.healer) < Pm(c, PRM_ARMS_DISARM_HEALER_HP);
            // v108: also our own target whenever it has its weapon (v106 duel mirror: the old Arms disarmed us once per
            // duel, we disarmed it 0.47 times - 10 s of no weapon damage on our side only)
            bool weaponDmg = e == t && Hp(e) > Pm(c, PRM_ARMS_DISARM_TGT_HP) && e->getClass() != CLASS_HUNTER;
            // arms.r3 AR_DISARM: not on contact - with 20-35 rage right after a Mortal Strike (the two swaps lose nothing)
            // (once the swap to defensive stance is made the Disarm goes out: r3a cells had 1.4 swaps and 0.6 Disarms per
            // duel - rage rose above the window while the global cooldown ran)
            if (weaponDmg && !burst && ArmsR3(c, AR_DISARM) && bot->GetShapeshiftForm() != FORM_DEFENSIVESTANCE)
            {
                uint32 const msId = Rank(c, W_MORTAL);
                uint32 const rg = bot->GetPower(POWER_RAGE);
                weaponDmg = rg >= 200 && rg <= 350 && msId && bot->GetSpellCooldownDelay(msId) >= 2000 && c.s->engageMs &&
                            c.now - c.s->engageMs > 3000;
            }
            if ((burst || onHealer || weaponDmg || Hp(bot) < Pm(c, PRM_ARMS_DISARM_SELF_HP)) && BtPvp::DrAllows(e, Rank(c, W_DISARM)) &&
                CastM(c, e, W_DISARM, "disarm"))
                return true;
        }
        // Retaliation when a melee beats on us below 70% (battle stance; v108: was 50%, the old Arms casts it every duel);
        // v110: at once vs a melee in contact (a 1v1 warrior fight lasts ~25 s: below 70% it came too late, 0.5 per
        // fight vs the old Arms 1.0)
        if ((Hp(bot) < Pm(c, PRM_ARMS_RETAL_HP) || (c.enemies.size() == 1 && Pm(c, PRM_ARMS_RETAL_1V1) >= 0.5f)) && MeleeOn(c, bot, 5.0f) && CastM(c, bot, W_RETALIATION, "retaliation"))
            return true;
        // v108: Intimidating Shout as a defensive when low and a melee is on us (time for Enraged Regeneration / a
        // potion): the rotation does not hit a target in our breakable CC
        if (Hp(bot) < Pm(c, PRM_ARMS_INTIM_HP))
            if (Player* m = MeleeOn(c, bot, 6.0f))
                if (!FearImmune(m) && !PhysImmune(m) && BtPvp::DrAllows(m, Rank(c, W_INTIMIDATE)) && CastM(c, m, W_INTIMIDATE, "intimidating shout (defensive)"))
                    return true;
        // Sweeping Strikes with two enemies in reach (off-GCD)
        int n = 0;
        for (Player* e : c.enemies)
            if (bot->IsWithinMeleeRange(e) && !InBreakableCc(e))
                ++n;
        if (n >= 2 && !OurCcNear(c, 8.0f))
            CastM(c, bot, W_SWEEPING, "sweeping strikes");
        return false;
    }

    bool ArmsRotation(Ctx& c, Player* t, bool killWindow)
    {
        Player* bot = c.bot;
        if (!t || InBreakableCc(t) || DamageImmune(t))
            return false;
        uint32 rage = bot->GetPower(POWER_RAGE) / 10;
        // kiting target out of reach: Heroic Throw (30 yd, 1 min cd; the Prot brain has it, Arms never threw)
        // (arms.r3 AR_OPEN: not during a Charge / Intercept or right after it - the throw went out in the Charge flight
        // and its global cooldown covered the whole Charge stun)
        bool const throwHold = ArmsR3(c, AR_OPEN) && (ForcedMove(c) || c.now - c.s->lastGapMs < 2500);
        if (!throwHold && !bot->IsWithinMeleeRange(t) && Dist(bot, t) > Pm(c, PRM_ARMS_THROW_MIN_YD) && CastM(c, t, W_HEROIC_THROW, "heroic throw"))
            return true;
        // arms.r3 AR_OPCAST: Unrelenting Assault - an Overpower on a casting target halves its spell damage and healing
        // for 6 s; a Taste for Blood proc (60503, 9 s) on a caster waits for that cast while it has > 4 s left
        bool opHold = false;
        if (ArmsR3(c, AR_OPCAST) && !PhysImmune(t))
        {
            Spell* cs = t->GetCurrentSpell(CURRENT_GENERIC_SPELL);
            bool casting = cs && cs->getState() == SPELL_STATE_PREPARING && cs->GetCastTime() >= 500 && cs->GetCastTimeRemaining() > 100;
            if (!casting && t->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
                casting = true;
            if (casting && CastM(c, t, W_OVERPOWER, "overpower (casting target)"))
                return true;
            if (!casting && !IsMeleeP(t) && !ArmsEvading(t) && Hp(t) > 25.0f)
                if (Aura* tfb = bot->GetAura(60503))
                    opHold = tfb->GetDuration() > 4000;
        }
        if (Hp(t) < Pm(c, PRM_ARMS_EXECUTE_HP) && CastM(c, t, W_EXECUTE, "execute"))
            return true;
        // arms.dodge_play bit 1: Overpower (cannot be dodged, 5 rage) ahead of Mortal Strike under Evasion, and whenever
        // the healing debuff still holds >= 3 s (Mortal Strike uptime is not at stake)
        if (uint32(Pm(c, PRM_ARMS_DODGE_PLAY)) & 1u)
        {
            Aura* ms = t->GetAura(Rank(c, W_MORTAL), bot->GetGUID());
            if (!opHold && (ArmsEvading(t) || (ms && ms->GetDuration() >= 3000 && !ArmsMsReserve(c, t, 5))) && CastM(c, t, W_OVERPOWER, "overpower (first)"))
                return true;
        }
        // arms.ms_uptime: a Mortal Strike that a spender was held back for in the last 3 s
        if (CastM(c, t, W_MORTAL, c.s->armsReserveMs && c.now - c.s->armsReserveMs < 3000 ? "mortal strike (reserved)" : "mortal strike"))
        {
            c.s->armsReserveMs = 0;
            return true;
        }
        if (!opHold && !ArmsMsReserve(c, t, 5) && CastM(c, t, W_OVERPOWER, "overpower"))
            return true;
        // arms.sudden_death: Execute on the proc at any HP - after Mortal Strike / Overpower, and only while Mortal
        // Strike is >= 1.5 s away or rage is plenty (the Execute drains rage down to the 10 the talent keeps)
        if (Pm(c, PRM_ARMS_SUDDEN_DEATH) >= 0.5f && bot->HasAura(ARMS_SUDDEN_DEATH_BUFF) && !PhysImmune(t) && !ArmsEvading(t) &&
            !ArmsMsReserve(c, t, 1000))
        {
            uint32 msId = Rank(c, W_MORTAL);
            if ((rage >= 60 || (msId && bot->GetSpellCooldownDelay(msId) >= 1500)) && CastM(c, t, W_EXECUTE, "execute (sudden death)"))
                return true;
        }
        uint32 rend = Rank(c, W_REND);
        if (rend && !t->HasAura(rend, bot->GetGUID()) && !PhysImmune(t) && Hp(t) > Pm(c, PRM_ARMS_REND_MIN_HP) && !ArmsMsReserve(c, t, 10) && CastM(c, t, W_REND, "rend"))
            return true;
        // Slam only with an instant proc (Bloodsurge-like aura 46916); Victory Rush when it lights up
        if (bot->HasAura(46916) && CastM(c, t, W_SLAM, "slam (instant)"))
            return true;
        if (CastM(c, t, W_VICTORY, "victory rush"))
            return true;
        // Heroic Strike: next-swing rage dump (off-GCD), keep rage for Mortal Strike / Pummel
        // (arms.r3 AR_RAGE: a real dump only - 65 rage, or 50 while Mortal Strike is 3+ s away)
        uint32 hsRage = uint32(Pm(c, PRM_ARMS_HS_RAGE));
        if (ArmsR3(c, AR_RAGE) && !IsMeleeP(t))
        {
            uint32 const msId = Rank(c, W_MORTAL);
            hsRage = msId && bot->GetSpellCooldownDelay(msId) >= 3000 ? 50 : 65;
        }
        if (rage >= hsRage && bot->IsWithinMeleeRange(t) && !bot->GetCurrentSpell(CURRENT_MELEE_SPELL) &&
            !ArmsMsReserve(c, t, 15))
            Cast(c, t, W_HEROIC, "heroic strike (rage dump)");
        return false;
    }

    MeleeSpec const SPEC_WARRIOR_ARMS = {&KIT_ARMS, &ArmsRotation, &ArmsMaintain, &ArmsTricks};
}  // namespace BrainImpl
