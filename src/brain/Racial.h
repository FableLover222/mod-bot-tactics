/*
 * mod-bot-tactics - PvP brain: racial actives in a fight, key core.racial (bits, default 0 = the rules before).
 *
 * Before this key the brain used Every Man for Himself / Will of the Forsaken (BreakCc), Gift of the Naaru / Stoneform
 * (RacialSustain, HP thresholds) and, for melee only, Escape Artist / Blood Fury / Berserking (RoleMelee.h).
 * Shadowmeld, Arcane Torrent and War Stomp were never cast; casters / healers never used Blood Fury / Berserking or
 * Escape Artist. Owner (2026-11-26): every race uses its racial the way players did in 3.3.5 arenas. Symmetric: every
 * bot with the race gets the rule, the owner's team included.
 *
 * Values from the server's Spell.dbc (AC-built-3\data\dbc, read with build\spriest\dbcspell.pl):
 *   Shadowmeld 58984 120 s, Arcane Torrent 28730 / 25046 / 50613 120 s (2 s silence within 8 yd + mana / energy /
 *   runic power), War Stomp 20549 120 s (0.5 s cast, 2 s stun within 8 yd), Berserking 26297 180 s (haste), Blood Fury
 *   20572 / 33697 / 33702 120 s (AP / AP+SP / SP), Escape Artist 20589 105 s, Stoneform 20594 120 s.
 *   A cast whose target turns invisible fails its finish check (SpellInfo::CheckTarget -> CanSeeOrDetect).
 *
 *   RC_MELD    1  Shadowmeld (night elf) as a cast dodge: an enemy cast at us that is a CC (Polymorph, Fear, Cyclone,
 *                 Hex ...) or a 1.5 s+ damage cast (Chaos Bolt, Pyroblast, Lava Burst, Mind Blast is too short) ends
 *                 within 400 ms. We stop moving and hold the meld 700 ms so our own next action does not break it.
 *   RC_TORRENT 2  Arcane Torrent (blood elf): an enemy within 8 yd casts a heal / a CC / a 1.5 s+ cast, or the enemy
 *                 healer stands within 8 yd while one of its team is below 35% (2 s for the kill).
 *   RC_STOMP   4  War Stomp (tauren): an enemy within 8 yd casts a heal / a CC; the enemy healer within 8 yd in the kill
 *                 window (as above); a non-melee bot with an uncontrolled melee on it below 60% (2 s to heal / walk).
 *   RC_BURST   8  Blood Fury / Berserking for ranged and healers (melee already had them): ranged with its target below
 *                 60% and in reach; a healer with an ally below 45% (haste / spell power for the heals).
 *   RC_ESCAPE 16  Escape Artist for ranged and healers: rooted, or snared with a melee within 10 yd.
 *   RC_STONE  32  Stoneform (dwarf) off a bleed / poison / disease under a melee below 85% (RacialSustain waits for 60%).
 */

namespace BrainImpl
{
    enum : uint32 { RC_MELD = 1, RC_TORRENT = 2, RC_STOMP = 4, RC_BURST = 8, RC_ESCAPE = 16, RC_STONE = 32 };
    enum : uint32 { RC_SHADOWMELD = 58984, RC_WARSTOMP = 20549 };

    inline bool RacialOn(Ctx& c, uint32 bit) { return (uint32(Pm(c, PRM_CORE_RACIAL)) & bit) != 0; }

    std::mutex g_racialLock;
    std::unordered_map<uint64, uint32> g_meldUntil;  // bot guid -> hold the meld until this ms

    // the racial spell the bot has from a list, ready
    uint32 RacialReady(Player* bot, std::initializer_list<uint32> ids)
    {
        for (uint32 id : ids)
            if (bot->HasSpell(id) && !bot->HasSpellCooldown(id))
                return id;
        return 0;
    }

    bool RacialCast(Ctx& c, Unit* t, uint32 id, char const* what)
    {
        if (!id || c.bot->CastSpell(t, id, false) != SPELL_CAST_OK)
            return false;
        Act(c, what);
        return true;
    }

    bool RacialIsHeal(SpellInfo const* si)
    {
        return si && (si->HasEffect(SPELL_EFFECT_HEAL) || si->HasAura(SPELL_AURA_PERIODIC_HEAL));
    }

    // an enemy within r yd casting something worth stopping: a heal, a CC, or a 1.5 s+ cast
    Player* RacialCasterNear(Ctx& c, float r)
    {
        for (Player* e : c.enemies)
        {
            if (Dist(c.bot, e) > r || Controlled(e) || DamageImmune(e))
                continue;
            Spell* sp = CastingNow(e);
            if (!sp)
                sp = e->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
            if (!sp)
                continue;
            SpellInfo const* si = sp->GetSpellInfo();
            if (RacialIsHeal(si) || BtPvp::IsCcSpell(si) || sp->GetCastTime() >= 1500)
                return e;
        }
        return nullptr;
    }

    // the enemy healer within r yd while one of its team is below 35% (the kill window)
    Player* RacialHealerInWindow(Ctx& c, float r)
    {
        bool window = false;
        for (Player* e : c.enemies)
            if (Hp(e) < 35.0f && !DamageImmune(e))
                window = true;
        if (!window)
            return nullptr;
        for (Player* e : c.enemies)
            if (IsHealerP(e) && Dist(c.bot, e) <= r && !Controlled(e) && !InBreakableCc(e) && !DamageImmune(e))
                return e;
        return nullptr;
    }

    // true = a racial went out / we hold the meld (the tick ends)
    bool RacialTick(Ctx& c, bool melee, bool healer)
    {
        if (!uint32(Pm(c, PRM_CORE_RACIAL)))
            return false;
        Player* bot = c.bot;
        uint64 const key = bot->GetGUID().GetRawValue();
        // RC_MELD: hold the meld until the cast at us has failed
        if (bot->HasAura(RC_SHADOWMELD))
        {
            std::lock_guard<std::mutex> lock(g_racialLock);
            auto it = g_meldUntil.find(key);
            if (it != g_meldUntil.end() && c.now < it->second)
                return true;
        }
        if (c.enemies.empty())
            return false;
        float const hp = Hp(bot);

        if (RacialOn(c, RC_MELD) && bot->HasSpell(RC_SHADOWMELD) && !bot->HasSpellCooldown(RC_SHADOWMELD))
            for (Player* e : c.enemies)
            {
                Spell* sp = CastingNow(e);
                if (!sp || sp->m_targets.GetUnitTarget() != bot)
                    continue;
                SpellInfo const* si = sp->GetSpellInfo();
                int32 const left = sp->GetCastTimeRemaining();
                bool const big = BtPvp::IsCcSpell(si) || (!si->IsPositive() && sp->GetCastTime() >= 1500);
                if (!big || left > 400 || left < 0)
                    continue;
                if (MovingNow(bot))
                    StopMove(c);
                if (RacialCast(c, bot, RC_SHADOWMELD, BtPvp::IsCcSpell(si) ? "shadowmeld (dodge cc)" : "shadowmeld (dodge cast)"))
                {
                    std::lock_guard<std::mutex> lock(g_racialLock);
                    g_meldUntil[key] = c.now + 700;
                    return true;
                }
            }

        if (RacialOn(c, RC_TORRENT))
            if (uint32 id = RacialReady(bot, {28730, 25046, 50613}))
            {
                if (RacialCasterNear(c, 8.0f) && RacialCast(c, bot, id, "arcane torrent (cast)"))
                    return true;
                if (RacialHealerInWindow(c, 8.0f) && RacialCast(c, bot, id, "arcane torrent (healer, kill window)"))
                    return true;
            }

        if (RacialOn(c, RC_STOMP) && bot->HasSpell(RC_WARSTOMP) && !bot->HasSpellCooldown(RC_WARSTOMP) && !Casting(bot))
        {
            char const* why = nullptr;
            if (Player* e = RacialCasterNear(c, 8.0f))
                why = BtPvp::DrAllows(e, RC_WARSTOMP) ? "war stomp (cast)" : nullptr;
            if (!why)
                if (Player* e = RacialHealerInWindow(c, 8.0f))
                    why = BtPvp::DrAllows(e, RC_WARSTOMP) ? "war stomp (healer, kill window)" : nullptr;
            if (!why && !melee && hp < 60.0f)
                if (Player* m = MeleeOn(c, bot, 6.0f))
                    if (!Controlled(m) && !InBreakableCc(m) && BtPvp::DrAllows(m, RC_WARSTOMP))
                        why = "war stomp (melee on us)";
            if (why)
            {
                if (MovingNow(bot))
                    StopMove(c);
                if (RacialCast(c, bot, RC_WARSTOMP, why))
                    return true;
            }
        }

        if (RacialOn(c, RC_BURST) && !melee)
        {
            bool go = false;
            if (healer)
            {
                for (Player* a : c.allies)
                    if (Hp(a) < 45.0f && Dist(bot, a) < 40.0f)
                        go = true;
            }
            else if (Unit* t = bot->GetVictim() ? bot->GetVictim() : ObjectAccessor::GetUnit(*bot, bot->GetTarget()))
                go = t->IsPlayer() && t->IsAlive() && Hp(t) < 60.0f && !DamageImmune(t) && Dist(bot, t) < 36.0f;
            if (go)
            {
                if (RacialCast(c, bot, RacialReady(bot, {33702, 33697, 20572}), "blood fury (caster)"))
                    return false;  // off the GCD: the tick goes on
                if (RacialCast(c, bot, RacialReady(bot, {26297}), "berserking (caster)"))
                    return false;
            }
        }

        if (RacialOn(c, RC_ESCAPE) && !melee && bot->HasSpell(20589) && !bot->HasSpellCooldown(20589) &&
            !Controlled(bot) && (Rooted(bot) || (Slowed(bot) && MeleeOn(c, bot, 10.0f))) &&
            (MeleeOn(c, bot, 10.0f) || Rooted(bot)) && RacialCast(c, bot, 20589, "escape artist (caster)"))
            return true;

        if (RacialOn(c, RC_STONE) && hp < 85.0f && bot->HasSpell(20594) && !bot->HasSpellCooldown(20594) &&
            MeleeOn(c, bot, 8.0f))
        {
            bool dirty = false;
            for (auto const& [id, app] : bot->GetAppliedAuras())
            {
                Aura const* a = app->GetBase();
                SpellInfo const* si = a->GetSpellInfo();
                if (app->IsPositive() || !si)
                    continue;
                if (si->Dispel == DISPEL_POISON || si->Dispel == DISPEL_DISEASE || si->Mechanic == MECHANIC_BLEED ||
                    (si->GetAllEffectsMechanicMask() & (1u << MECHANIC_BLEED)))
                    dirty = true;
            }
            if (dirty && RacialCast(c, bot, 20594, "stoneform (bleed / poison)"))
                return false;
        }
        return false;
    }
}  // namespace BrainImpl
