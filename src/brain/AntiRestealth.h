/*
 * mod-bot-tactics - PvP brain: shared anti-restealth layer (switch core.anti_restealth, default 0 = off).
 *
 * Owner, live 2026-11-17: after a bot Fears / Psychic Screams / Intimidating Shouts his Assassination rogue, or when the
 * rogue just runs out of range, the bots stop doing damage to him, he drops out of combat (5 s without a hostile act) and
 * re-stealths. Every role layer calls AntiRestealth(c) once its survival / peel checks are done; it acts only on an enemy
 * rogue (or a druid in cat form) that is escaping:
 *   - feared by us (fear still has > 3.5 s: wait - a hit now would only break the fear; it must not leave combat), or
 *   - out of combat already (stealth is imminent), or
 *   - out of reach (> 12 yd) and not attacking us,
 * and that has no damage-over-time of ours. Then the class's instant ranged tool goes out: a DoT first (it keeps the rogue
 * in combat for its whole length and a single Cloak of Shadows / Vanish is needed to get rid of it), else an instant hit.
 * Bit 2 of the switch: a rogue that Vanishes next to us is answered with the class's self-centred AoE (Holy Nova, Arcane
 * Explosion, Blood Boil, Consecration; the warrior and the hunter have their own code in RoleMelee / RoleRanged).
 *
 * Included after the role layers (BrainImpl.h); AntiRestealth is forward-declared in Core.h.
 */

namespace BrainImpl
{
    namespace ar
    {
        // base ids (rank 1; Rank() resolves the bot's highest known rank)
        uint32 const SW_PAIN = 589, DEVOURING = 2944, HOLY_FIRE = 14914, MIND_BLAST = 8092, SW_DEATH = 32379, HOLY_NOVA = 15237;
        uint32 const CORRUPTION = 172, AGONY = 980, WL_COIL = 6789, SHADOW_BOLT = 686;
        uint32 const SERPENT = 1978, ARCANE_SHOT = 3044, H_MARK_ = 1130;
        uint32 const FLAME_SHOCK = 8050, EARTH_SHOCK = 8042, LIGHTNING = 403;
        uint32 const MOONFIRE = 8921, INSECT_SWARM = 5570, FAERIE = 770, FAERIE_FERAL = 16857;
        uint32 const ICE_LANCE = 30455, FIRE_BLAST = 2136, FROSTBOLT = 116, LIVING_BOMB = 44457, ARCANE_EXPL = 1449;
        uint32 const J_LIGHT = 20271, J_JUSTICE = 53407, WRATH_HAMMER = 24275, CONSECR = 26573;
        uint32 const SHOOT_THROWN = 2764;

        struct VanState
        {
            uint64 key = 0;
            uint32 seenMs = 0;
            uint32 lastMs = 0;
            uint8 tries = 0;
        };
        std::mutex g_vanLock;
        std::unordered_map<uint64, VanState> g_van;

        bool Stealthy(Player* e)
        {
            if (!e || !e->IsAlive())
                return false;
            if (e->getClass() == CLASS_ROGUE)
                return true;
            return e->getClass() == CLASS_DRUID && e->GetShapeshiftForm() == FORM_CAT;
        }

        // core.ar_fix (every class) | disc.ar_fix (kept: same bits): 1 no "runs" cast while the rogue fights an ally,
        // 2 mana floor
        uint32 ArFix(Ctx const& c) { return uint32(Pm(c, PRM_CORE_AR_FIX)) | uint32(Pm(c, PRM_DISC_AR_FIX)); }

        // disc.ar_fix bit 1: e fights an ally (its victim, or in combat with one within 8 yd): it is not escaping
        bool FightsAlly(Ctx& c, Player* e)
        {
            if (!e->IsInCombat())
                return false;
            Unit* v = e->GetVictim();
            for (Player* a : c.allies)
                if (a != c.bot && (a == v || Dist(a, e) < 8.0f))
                    return true;
            return false;
        }

        // any damage-over-time on e from one of our allies
        bool AllyDotOn(Ctx& c, Unit* e)
        {
            for (AuraEffect const* eff : e->GetAuraEffectsByType(SPELL_AURA_PERIODIC_DAMAGE))
            {
                ObjectGuid cg = eff->GetCasterGUID();
                for (Player* a : c.allies)
                    if (a->GetGUID() == cg)
                        return true;
            }
            return false;
        }

        // a cast-time spell is only safe when the target cannot kick it and we stand still
        bool CastSafe(Ctx& c, Unit* e, uint32 base)
        {
            if (MovingNow(c.bot))
                return false;
            uint32 id = Rank(c, base);
            SpellInfo const* si = id ? sSpellMgr->GetSpellInfo(id) : nullptr;
            if (!si)
                return false;
            int32 ms = si->CalcCastTime(c.bot);
            if (ms <= 0)
                return true;
            return !InterruptThreat(c, uint32(ms), true) && Dist(c.bot, e) > 8.0f;
        }

        bool TryCast(Ctx& c, Unit* e, uint32 base, char const* what, bool needSafe = false)
        {
            if (!base || !Rank(c, base))
                return false;
            if (needSafe && !CastSafe(c, e, base))
                return false;
            return Cast(c, e, base, what);
        }

        // our instant DoT first, then (when `hit`) an instant or safe hit
        bool Pressure(Ctx& c, Player* e, bool hit)
        {
            Player* bot = c.bot;
            float d = Dist(bot, e);
            bool haveDot = AllyDotOn(c, e);
            switch (bot->getClass())
            {
                case CLASS_PRIEST:
                {
                    bool const holyLow =
                        (ArFix(c) & 2u) && ManaPct(bot) < Pm(c, PRM_DISC_AR_MANA_HIT);
                    if (!haveDot && (TryCast(c, e, SW_PAIN, "sw:pain (anti-restealth)") || TryCast(c, e, DEVOURING, "devouring plague (anti-restealth)") ||
                                     (!holyLow && TryCast(c, e, HOLY_FIRE, "holy fire (anti-restealth)", true))))
                        return true;
                    if (hit && (TryCast(c, e, MIND_BLAST, "mind blast (anti-restealth)", true) ||
                                (Hp(e) < 25.0f && TryCast(c, e, SW_DEATH, "sw:death (anti-restealth)"))))
                        return true;
                    break;
                }
                case CLASS_WARLOCK:
                    if (!haveDot && (TryCast(c, e, CORRUPTION, "corruption (anti-restealth)") || TryCast(c, e, AGONY, "curse of agony (anti-restealth)")))
                        return true;
                    if (hit && (TryCast(c, e, WL_COIL, "death coil (anti-restealth)") || TryCast(c, e, SHADOW_BOLT, "shadow bolt (anti-restealth)", true)))
                        return true;
                    break;
                case CLASS_HUNTER:
                    if (!haveDot && TryCast(c, e, SERPENT, "serpent sting (anti-restealth)"))
                        return true;
                    if (hit && d > 8.0f && TryCast(c, e, ARCANE_SHOT, "arcane shot (anti-restealth)"))
                        return true;
                    break;
                case CLASS_SHAMAN:
                    if (!haveDot && TryCast(c, e, FLAME_SHOCK, "flame shock (anti-restealth)"))
                        return true;
                    if (hit && (TryCast(c, e, EARTH_SHOCK, "earth shock (anti-restealth)") || TryCast(c, e, LIGHTNING, "lightning bolt (anti-restealth)", true)))
                        return true;
                    break;
                case CLASS_DRUID:
                    if (!haveDot && (TryCast(c, e, MOONFIRE, "moonfire (anti-restealth)") || TryCast(c, e, INSECT_SWARM, "insect swarm (anti-restealth)")))
                        return true;
                    if (hit && !e->HasAura(Rank(c, FAERIE)) && (TryCast(c, e, FAERIE_FERAL, "faerie fire feral (anti-restealth)") ||
                                                                TryCast(c, e, FAERIE, "faerie fire (anti-restealth)")))
                        return true;
                    break;
                case CLASS_MAGE:
                    if (!haveDot && TryCast(c, e, LIVING_BOMB, "living bomb (anti-restealth)"))
                        return true;
                    if (hit && (TryCast(c, e, ICE_LANCE, "ice lance (anti-restealth)") || TryCast(c, e, FIRE_BLAST, "fire blast (anti-restealth)") ||
                                TryCast(c, e, FROSTBOLT, "frostbolt (anti-restealth)", true)))
                        return true;
                    break;
                case CLASS_DEATH_KNIGHT:
                    // Icy Touch applies Frost Fever (a DoT) and slows
                    if (!haveDot && TryCast(c, e, D_ICY, "icy touch (anti-restealth)"))
                        return true;
                    if (hit && (TryCast(c, e, D_COIL, "death coil (anti-restealth)") ||
                                (d > 10.0f && TryCast(c, e, D_GRIP, "death grip (anti-restealth)"))))
                        return true;
                    break;
                case CLASS_PALADIN:
                    if (hit && d <= 9.0f && TryCast(c, e, CONSECR, "consecration (anti-restealth)"))
                        return true;
                    if (hit && (TryCast(c, e, J_JUSTICE, "judgement of justice (anti-restealth)") ||
                                TryCast(c, e, J_LIGHT, "judgement (anti-restealth)") ||
                                (Hp(e) < 20.0f && TryCast(c, e, WRATH_HAMMER, "hammer of wrath (anti-restealth)"))))
                        return true;
                    break;
                case CLASS_WARRIOR:
                    if (hit)
                    {
                        if (d > 8.0f && TryCast(c, e, W_HEROIC_THROW, "heroic throw (anti-restealth)"))
                            return true;
                        if (d > 8.0f && d < 25.0f && !Rooted(bot) && CastM(c, e, W_INTERCEPT, "intercept (anti-restealth)"))
                            return true;
                        if (d > 8.0f && bot->HasSpell(SHOOT_THROWN) && bot->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_RANGED) &&
                            !bot->HasSpellCooldown(SHOOT_THROWN) && Cast(c, e, SHOOT_THROWN, "shoot (anti-restealth)"))
                            return true;
                        if (d <= 9.0f && !Slowed(e) && TryCast(c, bot, W_HOWL, "piercing howl (anti-restealth)"))
                            return true;
                    }
                    break;
                default:
                    break;
            }
            return false;
        }

        // A rogue that vanished next to us: the class's self-centred AoE
        bool VanishAoe(Ctx& c)
        {
            Player* bot = c.bot;
            uint32 aoe = 0;
            switch (bot->getClass())
            {
                case CLASS_PRIEST: aoe = HOLY_NOVA; break;
                case CLASS_MAGE: aoe = ARCANE_EXPL; break;
                case CLASS_DEATH_KNIGHT: aoe = D_BOIL; break;
                case CLASS_PALADIN: aoe = CONSECR; break;
                default: return false;  // warrior / hunter: RoleMelee / RoleRanged
            }
            uint32 id = Rank(c, aoe);
            if (!id)
                return false;
            // hotfix 2026-11-18: mana users keep >= 30% mana, attempts per episode capped by core.stealth_aoe_max (<= 2 here)
            bool const aoeFix = Pm(c, PRM_CORE_STEALTH_AOE_FIX) > 0.5f;
            if (aoeFix && bot->getPowerType() == POWER_MANA && ManaPct(bot) < 30.0f)
                return false;
            if ((ArFix(c) & 2u) && bot->getPowerType() == POWER_MANA && ManaPct(bot) < Pm(c, PRM_DISC_AR_MANA_DOT))
                return false;
            uint32 const maxTries = aoeFix ? std::min<uint32>(2u, uint32(Pm(c, PRM_CORE_STEALTH_AOE_MAX))) : 2u;
            for (Ctx::Ghost const& g : c.hidden)
            {
                if (!g.p || !g.p->IsAlive() || !g.p->HasStealthAura() || g.age < 500 || g.age > 3000)
                    continue;
                uint64 key = g.p->GetGUID().GetRawValue();
                uint32 seenMs = c.now - g.age;
                VanState st;
                {
                    std::lock_guard<std::mutex> lock(g_vanLock);
                    VanState& v = g_van[bot->GetGUID().GetRawValue()];
                    if (v.key != key || (seenMs > v.seenMs + 1500) || (v.seenMs > seenMs + 1500))
                    {
                        v.key = key;
                        v.seenMs = seenMs;
                        v.tries = 0;
                        v.lastMs = 0;
                    }
                    st = v;
                }
                if (st.tries >= maxTries || (st.lastMs && c.now - st.lastMs < 1500))
                    continue;
                SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
                float rad = si ? si->GetEffect(EFFECT_0).CalcRadius(bot) : 0.0f;
                if (rad <= 0.0f)
                    rad = 10.0f;
                float d = bot->GetDistance(g.x, g.y, g.z) + 2.5f * float(g.age) / 1000.0f;
                if (d > rad)
                    continue;
                if (Cast(c, bot, aoe, "aoe reveal (anti-restealth)"))
                {
                    std::lock_guard<std::mutex> lock(g_vanLock);
                    VanState& v = g_van[bot->GetGUID().GetRawValue()];
                    ++v.tries;
                    v.lastMs = c.now;
                    return true;
                }
            }
            return false;
        }
    }  // namespace ar

    // true = an action was taken this tick
    bool AntiRestealth(Ctx& c)
    {
        int sw = int(Pm(c, PRM_CORE_ANTI_RESTEALTH));
        if (sw <= 0)
            return false;
        Player* bot = c.bot;
        if (!bot->IsAlive() || Casting(bot) || Controlled(bot) || bot->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
            return false;
        // Enhancement shaman: 95/96 -> 84/96 duels won vs the rogue bot with the hook on (bench6 2026-11-18): it stays on its melee rotation
        if (bot->getClass() == CLASS_SHAMAN && c.s->tab == 1)
            return false;
        if ((sw & 2) && ar::VanishAoe(c))
            return true;
        if (!(sw & 1))
            return false;
        // a melee on us that is not the rogue: not now
        Player* onMe = MeleeOn(c, bot, 6.0f);
        uint32 const arFix = ar::ArFix(c);
        float const myMana = ManaPct(bot);
        if ((arFix & 2u) && bot->getPowerType() == POWER_MANA && myMana < Pm(c, PRM_DISC_AR_MANA_DOT))
            return false;
        for (Player* e : c.enemies)
        {
            if (!ar::Stealthy(e) || e == onMe || SpellImmune(c, e) || e->HasAuraType(SPELL_AURA_MOD_STUN) || e->HasStealthAura())
                continue;
            if (onMe && Hp(bot) < 60.0f)
                return false;
            float d = Dist(bot, e);
            if (d > 38.0f || !Los(bot, e))
                continue;
            bool feared = e->HasAuraType(SPELL_AURA_MOD_FEAR);
            bool ooc = !e->IsInCombat();
            bool runs = d > 12.0f && e->GetVictim() != bot && !feared;
            if (runs && (arFix & 1u) && ar::FightsAlly(c, e))
                runs = false;
            if (!feared && !ooc && !runs)
                continue;
            // feared and still in combat with a long fear left: hitting now only breaks it
            if (feared && !ooc && HardCcLeft(e) > 3500)
                continue;
            if (ar::AllyDotOn(c, e) && !ooc && !runs)
                continue;
            // direct hits only where a DoT cannot keep him in combat (out of combat now, or he runs with nothing on him)
            bool hit = ooc || runs || feared;
            // disc.ar_fix bit 2: no cast-time hit (Mind Blast, Holy Fire) on a low bar
            if ((arFix & 2u) && bot->getPowerType() == POWER_MANA && myMana < Pm(c, PRM_DISC_AR_MANA_HIT))
                hit = false;
            if (ar::Pressure(c, e, hit))
                return true;
        }
        return false;
    }
}  // namespace BrainImpl
