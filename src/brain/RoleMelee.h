/*
 * mod-bot-tactics - PvP brain: MELEE role layer (Stage 2: Arms warrior, Unholy DK, Ret paladin).
 *
 * Per tick, in this order:
 *   reflexes     interrupt any enemy heal / CC cast in reach (kit.interrupt), anti-fear before a fear lands
 *                (Berserker Rage / Lichborne vs a ready Psychic Scream in 10 yd or a fear cast on us)
 *   survival     immunity < 22%, big reduction < 40%, self heal < 45%, anti-magic vs casts on us; emergency save /
 *                physical immunity / freedom for our healer
 *   peel         enemy melee on our healer (and our healer < 65% or trained by two): short CC, snare, pull,
 *                freedom; with the healer < 45% we switch our attack onto that melee for a few seconds
 *   kill window  kill target < 45%: CC the enemy healer (Intimidating Shout / Strangulate / Repentance / Hammer of
 *                Justice; a short walk to it when it is close), burst cooldowns, immunity break on a bubble
 *   stick        gap closers (Charge / Intercept, Death Grip on a target that runs or hides), keep the target
 *                snared, freedom on ourselves, chase with pathing; a kill target out of LOS for 3 s while another
 *                enemy is close = local swap for 5 s (no blind pillar chase)
 *   rotation     spec hook
 * Stance-bound spells (warrior) switch stance first (any stance listed by the spell, battle preferred).
 */

namespace BrainImpl
{
    struct MeleeSpec
    {
        Kit const* kit;
        // rotation on the target; killWindow = target low (burst / execute)
        bool (*Rotation)(Ctx& c, Player* t, bool killWindow);
        // upkeep (stance / presence / seal / buffs / pet); true = used the GCD
        bool (*Maintain)(Ctx& c, Player* t);
        // class tricks that do not fit a kit slot (pet stun, Cleanse a teammate, Death Pact ...); true = used the GCD
        bool (*Tricks)(Ctx& c, Player* t, bool killWindow);
    };

    bool OurCcNear(Ctx& c, float r)
    {
        for (Player* e : c.enemies)
            if (Dist(c.bot, e) <= r && (InBreakableCc(e) || (c.co->ccPending == e->GetGUID() && c.now - c.co->ccPendingMs < 1500)))
                return true;
        return false;
    }

    // u immune to the snare part of spell `first` (Dispersion, Bladestorm, Hand of Freedom, Master's Call ...): the cast
    // still "succeeds" but nothing lands (mv2 Fury vs Shadow priest: Hamstring every GCD through a 6 s Dispersion).
    bool SnareImmune(Ctx& c, Unit* u, uint32 first)
    {
        uint32 id = Rank(c, first);
        SpellInfo const* si = id ? sSpellMgr->GetSpellInfo(id) : nullptr;
        if (!si)
            return true;
        for (SpellEffectInfo const& eff : si->GetEffects())
            if (eff.ApplyAuraName == SPELL_AURA_MOD_DECREASE_SPEED && u->IsImmunedToSpellEffect(si, eff.EffectIndex, c.bot))
                return true;
        return false;
    }

    // Target at / past the fight-area edge: MoveTo clamps an approach point to the edge and we stall short of the target
    // (mv4 Combat vs Frost mage: 2 min in stealth 5.7 yd from a mage that blinked over the edge -> draw). Chase it
    // directly instead; true = handled (we are on our way).
    bool ChaseOverEdge(Ctx& c, Unit* t, char const* why)
    {
        Player* bot = c.bot;
        if (!c.bounded || !t || Rooted(bot) || Controlled(bot) || ForcedMove(c) ||
            std::hypot(t->GetPositionX() - c.bx, t->GetPositionY() - c.by) <= c.br - 3.0f)
            return false;
        if (bot->IsWithinMeleeRange(t))
            return false;
        // on our way: let it run (a fresh path every 1.5 s at most)
        if ((MovingNow(bot) && c.now - c.s->moveMs < 1500) || c.now - c.s->moveMs < 1000)
            return true;
        MotionMaster* mm = bot->GetMotionMaster();
        // mv6/mv9: a chase toward a mage that blinked over the edge stood still for 2 min, 7-12 yd short (partial path;
        // draws). So: a fresh path to the target's own spot (unclamped) every 1.5 s; when that did not move us (still
        // standing within 3.5 s of the last order) and only for a short, flat, open step (never through walls / off
        // ledges: target within 10 yd, LOS, |dz| < 2 yd, ground at the destination within 2 yd of our height) the
        // straight line without a path to 1.5 yd short of it.
        float a = std::atan2(t->GetPositionY() - bot->GetPositionY(), t->GetPositionX() - bot->GetPositionX());
        float d = std::max(0.0f, bot->GetDistance2d(t) - 1.5f);
        float px = bot->GetPositionX() + std::cos(a) * d, py = bot->GetPositionY() + std::sin(a) * d;
        bool straight = false;
        float gz = bot->GetPositionZ();
        if (!MovingNow(bot) && c.s->moveMs && c.now - c.s->moveMs < 3500 && bot->GetDistance2d(t) < 10.0f &&
            std::fabs(t->GetPositionZ() - bot->GetPositionZ()) < 2.0f && Los(bot, t))
        {
            gz = bot->GetMap()->GetHeight(bot->GetPhaseMask(), px, py, bot->GetPositionZ() + 2.0f, true, 10.0f);
            straight = gz > INVALID_HEIGHT + 1.0f && std::fabs(gz - bot->GetPositionZ()) <= 2.0f;
        }
        mm->Clear();
        if (straight)
            mm->MovePoint(0, px, py, gz, FORCED_MOVEMENT_NONE, 0.f, 0.0f, false);
        else
            mm->MovePoint(0, t->GetPositionX(), t->GetPositionY(), t->GetPositionZ());
        c.s->moving = true;
        c.s->moveMs = c.now;
        Act(c, straight ? "straight to target (no path)" : why);
        return true;
    }

    // Warrior stance hold (audit 2026-11-16: brain Arms swapped ~9 times per duel, battle <-> berserker every 1.2 s: a
    // berserker swap for Recklessness that could not go out yet (GCD), then a battle swap for an Overpower without a
    // dodge, and again). A swap is made for one spell; the stance is held for it until it goes out or 3 s pass. A swap
    // whose spell never went out blocks new swaps for that spell for 10 s. The Maintain hooks do not swap home while
    // held.
    bool StanceHeld(Ctx& c)
    {
        BotState& s = *c.s;
        if (!s.stanceFor)
            return false;
        if (c.now < s.stanceForUntil)
            return true;
        s.swapBlockSpell = s.stanceFor;
        s.swapBlockUntil = c.now + 10000;
        s.stanceFor = 0;
        return false;
    }

    // arms.stance_keep: the rage a stance swap keeps, computed as the core does in AuraEffect::HandleAuraModShapeshift
    // (warrior spells / talents with icon 139 = Stance Mastery + Tactical Mastery). Arms R2: the id-based estimate below
    // never allowed a swap for a spell above 10 rage (0 of ~8400 logged swaps; the core kept 25), so Disarm never went out.
    uint32 StanceKeepRage(Player* bot)
    {
        uint32 keep = 0;
        for (auto const& kv : bot->GetSpellMap())
        {
            if (kv.second->State == PLAYERSPELL_REMOVED || !kv.second->IsInSpec(bot->GetActiveSpec()))
                continue;
            SpellInfo const* si = sSpellMgr->GetSpellInfo(kv.first);
            if (si && si->SpellFamilyName == SPELLFAMILY_WARRIOR && si->SpellIconID == 139)
                keep += uint32(std::max(0, bot->CalculateSpellDamage(bot, si, 0))) * 10;
        }
        for (auto const& kv : bot->GetTalentMap())
        {
            if (kv.second->State == PLAYERSPELL_REMOVED || !kv.second->IsInSpec(bot->GetActiveSpec()))
                continue;
            SpellInfo const* si = sSpellMgr->GetSpellInfo(kv.first);
            if (si && si->SpellFamilyName == SPELLFAMILY_WARRIOR && si->SpellIconID == 139)
                keep += uint32(std::max(0, bot->CalculateSpellDamage(bot, si, 0))) * 10;
        }
        return keep;
    }

    // arms.ms_uptime: the target heals (itself or others) and Mortal Strike is ready within 1.5 s - a spender of `cost`
    // rage that would leave less than Mortal Strike's 30 waits. Marks the reservation for the telemetry string.
    // arms.r3 bits (Params.h, FABLE_R3.md; Arms only, 0 = the rules before). From the lost duels of 2026-11-22 (bench5,
    // 24 per opponent): Mortal Strike 3.4 per 31 s in melee vs Ret (gap median 7.8 s, p75 13.5 s at a 5 s cooldown),
    // under 30 rage in 14.5 of 32 s, 5.3 stance swaps, 3.7 Heroic Strikes fired at 44 rage on average.
    //   AR_GAP    Charge and Intercept went out 1.1 s apart on the opener (the second onto a target that was already
    //             stunned and, with core.forced_move, already in reach): the second closer is kept for the Blink /
    //             Disengage / knockback - none within 3 s of the first unless the target is 12+ yd away again.
    //   AR_RAGE   Heroic Strike takes the white hit's rage too (a 2H swing is ~14 rage): only as a real dump - from 65
    //             rage, or from 50 while Mortal Strike is 3+ s away. Rage is kept for a Mortal Strike that is ready
    //             within 1.5 s against every target (arms.ms_uptime did it for healing classes only; a death knight
    //             heals 16k per duel with Death Strike / Death Pact / Lichborne).
    //   AR_BURST  Bladestorm / Recklessness not into Pain Suppression, Divine Protection, Icebound Fortitude, Shield
    //             Wall, Barkskin, Deterrence, Dispersion; Bladestorm (6 s without Mortal Strike) right after a Mortal
    //             Strike, so the healing debuff covers it; no berserker swap for Recklessness above 30 rage.
    //   AR_OPCAST Unrelenting Assault: Overpower on a casting target halves its spell damage and healing for 6 s. It goes
    //             first on a target that is casting, and a Taste for Blood proc on a caster waits for the cast until
    //             the proc has 4 s left (the next proc comes 6 s after this one at the earliest - none is lost).
    //   AR_DISARM Disarm (defensive stance, 20 rage: the two swaps leave 5 rage) on a burst aura, or with 20-35 rage right
    //             after a Mortal Strike - not on contact, where it cost the first 6 s (first Mortal Strike at 8.5 s).
    //   AR_HAM    Hamstring on a priest / paladin / shaman that stands in melee only with 45+ rage (4.4 per Disc duel).
    //             No Hamstring on a target in execute range that stands in melee (Hamstring at 6% instead of the Execute).
    //   AR_MAGE   vs a mage the medallion is not spent on a root (Every Man for Himself went on the Water Elemental's
    //             Freeze 0.2 s into the duel; Deep Freeze, 5 s, came at 7.4 s): Bladestorm (arms.caster_lock bit 4) and
    //             the gap closers answer roots, the medallion is for Deep Freeze / Polymorph.
    //   AR_OPEN   no Heroic Throw during a Charge / Intercept flight or in the 2.5 s after it (its global cooldown covered
    //             the Charge stun: Charge 8.9 s, throw 9.1 s, stun over 10.5 s, no Mortal Strike).
    //   AR_SWAP   no swap out of battle stance for a spell while the global cooldown still blocks it.
    //   AR_SHOUT  Intimidating Shout on a lone caster that kites us inside 8 yd while we are snared / rooted.
    enum : uint32 { AR_GAP = 1, AR_RAGE = 2, AR_BURST = 4, AR_OPCAST = 8, AR_DISARM = 16, AR_HAM = 32, AR_MAGE = 64, AR_OPEN = 128,
                    AR_SWAP = 256, AR_SHOUT = 512 };
    inline bool ArmsR3(Ctx& c, uint32 bit)
    {
        // (only while our target is a non-melee: armsVsCaster is set every tick in ArmsMaintain. Against Ret / Unholy DK the
        // bits brought nothing - r3 = 127: 10 of 43 and 10 of 46 duels, core.forced_move alone 25 of 92 and 23 of 92 - so
        // against a melee target the rules stay exactly as they were.)
        return c.bot->getClass() == CLASS_WARRIOR && c.s->tab == 0 && c.s->armsVsCaster && (uint32(Pm(c, PRM_ARMS_R3)) & bit) != 0;
    }

    // arms.def (SpecWarriorArms.h ArmsDef) bits
    enum : uint32 { AD_RECK = 1, AD_INTERVENE = 2, AD_DEFSTANCE = 4, AD_WALL = 8, AD_KIT = 16 };
    inline uint32 ArmsDefBits(Ctx& c)
    {
        if (c.bot->getClass() != CLASS_WARRIOR || c.s->tab != 0)
            return 0;
        return uint32(Pm(c, PRM_ARMS_DEF));
    }
    // arms.def bit 4: Defensive Stance is held (no swap out of it but for an interrupt; Maintain does not swap home)
    inline bool ArmsDefHeld(Ctx& c)
    {
        return c.s->armsDefUntil && c.now < c.s->armsDefUntil && (ArmsDefBits(c) & AD_DEFSTANCE) &&
               c.bot->GetShapeshiftForm() == FORM_DEFENSIVESTANCE;
    }

    // AR_BURST: a damage reduction on u that outlasts most of a Bladestorm / the Recklessness charges
    bool ArmsWallUp(Unit* u)
    {
        for (uint32 a : {33206u, 498u, 48792u, 871u, 22812u, 19263u, 47585u})
            if (Aura* au = u->GetAura(a))
                if (au->GetDuration() > 1500)
                    return true;
        return false;
    }

    bool ArmsMsReserve(Ctx& c, Player* t, uint32 cost)
    {
        if (!t || c.bot->getClass() != CLASS_WARRIOR)
            return false;
        bool const r3 = ArmsR3(c, AR_RAGE) && !IsMeleeP(t);  // (r3a cells: vs Ret / DK the rage rules cost wins - 20 of 89 against 29 of 91 without; a melee on us feeds rage, the fight is 30 s)
        if (Pm(c, PRM_ARMS_MS_UPTIME) < 0.5f && !r3)
            return false;
        uint32 ms = Rank(c, W_MORTAL);
        if (!ms || c.bot->GetSpellCooldownDelay(ms) >= 1500)
            return false;
        uint8 cls = t->getClass();
        if (!r3 && !IsHealerP(t) && cls != CLASS_PALADIN && cls != CLASS_PRIEST && cls != CLASS_DRUID && cls != CLASS_SHAMAN)
            return false;
        if (c.bot->GetPower(POWER_RAGE) >= (30 + cost) * 10)
            return false;
        c.s->armsReserveMs = c.now;
        return true;
    }

    // fury.fable bits (Fury R1, SpecWarriorFury.h FF_*); 0 for every other spec
    uint32 FuryBits(Ctx& c)
    {
        uint32 v = uint32(Pm(c, PRM_FURY_FABLE));
        if (!v || c.bot->getClass() != CLASS_WARRIOR || AiFactory::GetPlayerSpecTab(c.bot) != 1)
            return 0;
        return v;
    }

    // Warrior stances: a stance-bound spell switches to a stance it allows first (battle > berserker > defensive).
    bool StanceFor(Ctx& c, uint32 id, Unit* t = nullptr)
    {
        if (c.bot->getClass() != CLASS_WARRIOR || !id)
            return true;
        SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
        if (!si || !si->Stances)
            return true;
        uint32 form = c.bot->GetShapeshiftForm();
        if (form && (si->Stances & (1u << (form - 1))))
            return true;
        // an aura lifts the stance requirement (Warbringer: Charge / Intercept / Intervene in any stance) - no swap, the
        // same check as Spell::CheckCast (mv11 Prot vs MM world: a battle / berserker swap per gap closer clamped rage
        // to ~10 for the whole fight)
        for (AuraEffect const* eff : c.bot->GetAuraEffectsByType(SPELL_AURA_MOD_IGNORE_SHAPESHIFT))
            if (eff->IsAffectedOnSpell(si))
                return true;
        if (c.now - c.s->lastStanceMs < 1200)
            return false;
        // arms.def bit 4: no swap out of the held Defensive Stance but for an interrupt
        if (ArmsDefHeld(c) && !si->HasEffect(SPELL_EFFECT_INTERRUPT_CAST))
            return false;
        // arms.r3 AR_SWAP: no swap for a spell that the running global cooldown still blocks. The swap came up to 1.5 s
        // before the cast could (berserker for Recklessness right after a Mortal Strike / Shattering Throw); when the
        // reason was gone by then the cast never came and the rage above 25 was lost for nothing (72 -> 25, twice).
        // (only out of battle stance: the way back for Overpower / Rend must not wait - r3c cells vs Disc with the first
        // version: Mortal Strike took every free global cooldown in berserker stance, 14.4 s there instead of 10.2,
        // Overpower on a cast 3.0 instead of 4.5 per duel, 1 of 24 won instead of 5)
        if (ArmsR3(c, AR_SWAP) && form == FORM_BATTLESTANCE && si->StartRecoveryTime && c.bot->GetGlobalCooldownMgr().HasGlobalCooldown(si))
            return false;
        // the stance is held for the spell of the last swap (an interrupt may still take it), and no swap for a spell
        // whose last swap was wasted
        if (!si->HasEffect(SPELL_EFFECT_INTERRUPT_CAST) && StanceHeld(c) && c.s->stanceFor != id)
            return false;
        if (c.s->swapBlockSpell == id && c.now < c.s->swapBlockUntil)
            return false;
        // combo point spells (Overpower: a dodge, or Taste for Blood which lifts the need) - not lit, no swap
        if (si->NeedsComboPoints() && !c.bot->GetComboPoints(t))
        {
            bool lifted = false;
            for (AuraEffect const* eff : c.bot->GetAuraEffectsByType(SPELL_AURA_ABILITY_IGNORE_AURASTATE))
                if (eff->IsAffectedOnSpell(si))
                    lifted = true;
            if (!lifted)
                return false;
        }
        // A swap drops rage to what Stance Mastery / Tactical Mastery keep, so no swap for a spell that could still not
        // go out after it: its caster aura state is not met (Victory Rush without Victorious - never in a duel -,
        // Overpower without a dodge) or it costs more rage than we would keep (audit 2026-11-16: brain Prot swapped to
        // battle stance ~23 times per duel, mostly for a Victory Rush that then failed, each swap dropping rage to 10)
        if (si->CasterAuraState && !c.bot->HasAuraState(AuraStateType(si->CasterAuraState), si, c.bot))
            return false;
        {
            uint32 keep = c.bot->HasSpell(12678) ? 100 : 0;  // Stance Mastery: 10 rage
            for (uint32 tm : {12677u, 12676u, 12295u})       // Tactical Mastery 3/2/1
                if (c.bot->HasSpell(tm))
                {
                    if (SpellInfo const* tmi = sSpellMgr->GetSpellInfo(tm))
                        keep += uint32(std::max(0, c.bot->CalculateSpellDamage(c.bot, tmi, 0))) * 10;
                    break;
                }
            if (Pm(c, PRM_ARMS_STANCE_KEEP) >= 0.5f)
                keep = std::max(keep, StanceKeepRage(c.bot));
            int32 cost = si->CalcPowerCost(c.bot, si->GetSchoolMask());
            if (cost > 0 && uint32(cost) > std::min(c.bot->GetPower(POWER_RAGE), keep))
                return false;
        }
        struct
        {
            uint32 form, spell;
        } const order[] = {{FORM_BATTLESTANCE, W_BATTLE}, {FORM_BERSERKERSTANCE, W_ZERKER}, {FORM_DEFENSIVESTANCE, W_DEFSTANCE}};
        for (auto const& o : order)
        {
            if (!(si->Stances & (1u << (o.form - 1))) || !c.bot->HasSpell(o.spell))
                continue;
            if (c.bot->CastSpell(c.bot, o.spell, false) == SPELL_CAST_OK)
            {
                c.s->lastStanceMs = c.now;
                c.s->stanceFor = id;
                c.s->stanceForUntil = c.now + 3000;
                char const* name = o.spell == W_BATTLE ? "battle" : (o.spell == W_ZERKER ? "berserker" : "defensive");
                Act(c, std::string(name) + " stance" + " (for " + si->SpellName[0] + ")");
                return c.bot->GetShapeshiftForm() == o.form;
            }
            return false;
        }
        return false;
    }

    // Cast with the warrior stance dance; worth a stance swap only when the spell is otherwise ready and in range.
    bool CastM(Ctx& c, Unit* t, uint32 first, char const* what)
    {
        uint32 id = Rank(c, first);
        if (!id || c.bot->HasSpellCooldown(id) || SharedCdHeld(c, id))
            return false;
        if (t && CloakBlocks(c, t, sSpellMgr->GetSpellInfo(id)))
            return false;
        if (TeamHold(c, t ? t : c.bot, id, sSpellMgr->GetSpellInfo(id)))  // no stance swap for a held cast
            return false;
        if (c.bot->getClass() == CLASS_WARRIOR)
        {
            SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
            if (si && si->Stances && t && t != c.bot)
            {
                float maxR = si->GetMaxRange(false, c.bot), minR = si->GetMinRange(false);
                float d = Dist(c.bot, t);
                bool inR = maxR <= 6.0f ? c.bot->IsWithinMeleeRange(t) : (d <= maxR - 0.5f && (minR <= 0.0f || d >= minR));
                if (!inR || !Los(c.bot, t))
                    return false;
            }
            if (!StanceFor(c, id, t && t != c.bot ? t : nullptr))
                return false;
            bool ok = Cast(c, t, first, what);
            if (ok && c.s->stanceFor == id)
                c.s->stanceFor = 0;  // the spell of the last swap went out: the stance hold ends
            return ok;
        }
        return Cast(c, t, first, what);
    }

    Player* EnemyHealer(Ctx& c)
    {
        for (Player* e : c.enemies)
            if (IsHealerP(e))
                return e;
        return nullptr;
    }

    // The melee's target: the coach's damage target, or a local swap (peel by pressure / unreachable kill target).
    Player* MeleeTarget(Ctx& c)
    {
        BotState& s = *c.s;
        Player* t = DamageTarget(c);
        if (s.swapTo && c.now < s.swapUntil)
        {
            Player* sw = ObjectAccessor::FindPlayer(s.swapTo);
            if (sw && std::find(c.enemies.begin(), c.enemies.end(), sw) != c.enemies.end() && !InBreakableCc(sw) &&
                !DamageImmune(sw))
                return sw;
            s.swapTo.Clear();
        }
        if (!t)
            return nullptr;
        // no blind pillar chase: kill target out of LOS for 3 s while another enemy is close and in LOS
        if (!Los(c.bot, t))
        {
            if (!s.noLosSince)
                s.noLosSince = c.now;
            if (c.now - s.noLosSince > uint32(Pm(c, PRM_MELEE_LOSSWAP_MS)))
                for (Player* e : c.enemies)
                    if (e != t && Dist(c.bot, e) < 15.0f && Los(c.bot, e) && !InBreakableCc(e) && !DamageImmune(e))
                    {
                        s.swapTo = e->GetGUID();
                        s.swapUntil = c.now + 5000;
                        s.noLosSince = 0;
                        Act(c, "swap (kill target behind pillar)");
                        return e;
                    }
        }
        else
            s.noLosSince = 0;
        return t;
    }

    bool MeleeSurvival(Ctx& c, Kit const& k)
    {
        Player* bot = c.bot;
        float hp = Hp(bot);
        bool attacked = false;
        for (Player* e : c.enemies)
            if (!Controlled(e) && (e->GetVictim() == bot || e->GetTarget() == bot->GetGUID()) && Dist(e, bot) < 30.0f)
                attacked = true;
        if (!attacked && hp > Pm(c, PRM_MELEE_UNATTACKED_HP))
            return false;
        if (k.immune && hp < Pm(c, PRM_MELEE_IMMUNE_HP) && !bot->HasAura(R_FORBEARANCE) && !bot->HasAura(61987) && Cast(c, bot, k.immune, "immunity (low)"))
            return true;
        // the save on ourselves (Lay on Hands) when the immunity is gone
        if (k.allySave && hp < Pm(c, PRM_MELEE_SELFSAVE_HP) && !bot->HasAura(R_FORBEARANCE) &&
            (!k.immune || OnCd(bot, Rank(c, k.immune)) || bot->HasAura(61987)) && Cast(c, bot, k.allySave, "self save"))
            return true;
        // a major defensive that shares Forbearance with the immunity (Divine Protection) only once the immunity is
        // on cooldown (smoke v77: Divine Protection at 40% locked Divine Shield out)
        bool sharesForbearance = k.immune == R_BUBBLE;
        // feral.def bit 1: Survival Instincts is kept for the low-HP bear while Frenzied Regeneration (22842) is ready -
        // the bear casts both (the regeneration heals in % of the raised max health)
        // (bit 4: only while a melee is on us - else the bear does not come and the kit casts it)
        uint32 const fdef = uint32(Pm(c, PRM_FERAL_DEF));
        bool const keepSi = k.defMajor == 61336 && (fdef & 1u) && bot->HasSpell(22842) && !bot->HasSpellCooldown(22842) &&
                            (!(fdef & 4u) || MeleeOn(c, bot, 8.0f));
        if (k.defMajor && !keepSi && hp < Pm(c, PRM_MELEE_DEFMAJOR_HP) && (!sharesForbearance || (OnCd(bot, Rank(c, k.immune)) && !bot->HasAura(R_FORBEARANCE) && !bot->HasAura(61987))) &&
            Cast(c, bot, k.defMajor, "major defensive"))
            return true;
        // v106: racial heals / Stoneform / healing potion (the brain had none; the old AI drinks at ~35%)
        if (RacialSustain(c, attacked))
            return true;
        // v106: Enraged Regeneration at 60% (was 50%: it heals 30% over 10 s, at 50% vs a Mortal Strike + burst the
        // warrior often died inside the heal)
        if (k.defMinor && hp < Pm(c, bot->getClass() == CLASS_WARRIOR ? PRM_MELEE_DEFMINOR_HP_WAR : PRM_MELEE_DEFMINOR_HP))
        {
            // Enraged Regeneration needs an enrage: Bloodrage / Berserker Rage first
            if (Cast(c, bot, k.defMinor, "self heal"))
                return true;
            if (bot->getClass() == CLASS_WARRIOR && !OnCd(bot, Rank(c, k.defMinor)) &&
                (Cast(c, bot, W_BLOODRAGE, "bloodrage (enrage for regen)") || Cast(c, bot, W_BERSERKER, "berserker rage (enrage for regen)")))
                return true;
        }
        // anti-magic vs a cast coming at us, or a caster on us while low
        if (k.antiMagic)
            for (Player* e : c.enemies)
            {
                // v109: also vs a DK / Ret beating on us (Death Coil, Icy Touch, Scourge Strike shadow, diseases, Judgement,
                // seals are magic; v106 DK mirror: the old DK cast AMS 1.1 per duel, the brain never)
                bool magicMelee = e->getClass() == CLASS_DEATH_KNIGHT || e->getClass() == CLASS_PALADIN;
                if (IsMeleeP(e) && !magicMelee)
                    continue;
                Spell* sp = e->GetCurrentSpell(CURRENT_GENERIC_SPELL);
                bool castAtUs = sp && sp->m_targets.GetUnitTarget() == bot && sp->GetCastTimeRemaining() < 800;
                if ((castAtUs || (hp < Pm(c, magicMelee ? PRM_MELEE_ANTIMAGIC_HP_MM : PRM_MELEE_ANTIMAGIC_HP) && e->GetVictim() == bot)) && Cast(c, bot, k.antiMagic, "anti-magic shell"))
                    return true;
            }
        return false;
    }

    // Anti-fear before it lands: a priest with Psychic Scream ready within 10 yd, or a fear cast at us.
    bool AntiFear(Ctx& c, Kit const& k)
    {
        if (!k.antiFear || c.now - c.s->lastAntiFearMs < 1000)
            return false;
        Player* bot = c.bot;
        uint32 id = Rank(c, k.antiFear);
        if (!id || bot->HasAura(id) || !Ready(c, id))
            return false;
        for (Player* e : c.enemies)
        {
            if (Controlled(e))
                continue;
            bool scream = e->getClass() == CLASS_PRIEST && Dist(e, bot) <= 10.0f;
            if (scream)
            {
                uint32 sc = 0;
                for (uint32 r : {10890u, 10888u, 8124u, 8122u})
                    if (e->HasSpell(r))
                    {
                        sc = r;
                        break;
                    }
                scream = sc && e->GetSpellCooldownDelay(sc) == 0;
            }
            Spell* sp = e->GetCurrentSpell(CURRENT_GENERIC_SPELL);
            bool fearCast = sp && sp->m_targets.GetUnitTarget() == bot && sp->GetSpellInfo()->HasAura(SPELL_AURA_MOD_FEAR);
            if ((scream || fearCast) && Cast(c, bot, k.antiFear, "anti-fear (pre-empt)"))
            {
                c.s->lastAntiFearMs = c.now;
                return true;
            }
        }
        return false;
    }

    // Peel for our healer: an enemy melee on it. Returns true when it used the GCD / an ability.
    bool MeleePeel(Ctx& c, Kit const& k, Player* tgt)
    {
        Player* bot = c.bot;
        BotState& s = *c.s;
        Player* healer = c.healer && c.healer != bot ? c.healer : nullptr;
        if (!healer)
            return false;
        Player* att = MeleeOn(c, healer, 6.0f);
        if (!att || PhysImmune(att))
            return false;
        // rogue.owner bit 2: a rogue still in stealth peels with its opener (stealth phase), not with a Gouge out of it
        if (bot->getClass() == CLASS_ROGUE && bot->HasStealthAura() && (uint32(Pm(c, PRM_ROGUE_OWNER)) & 2u))
            return false;
        int nOn = 0;
        for (Player* e : c.enemies)
            if (IsMeleeP(e) && !Controlled(e) && Dist(e, healer) <= 6.0f)
                ++nOn;
        float hh = Hp(healer);
        // v79: peel earlier (Arms + Disc mirror: our priest died first in 11 of 16; 65% was too late vs a Mortal Strike)
        if (hh > Pm(c, PRM_MELEE_PEEL_START_HP) && nOn < 2)
            return false;
        SetState(c, St::PeelMate);
        if (k.allySave && hh < 18.0f && Cast(c, healer, k.allySave, "save healer"))
            return true;
        if (k.allyProtect && hh < Pm(c, PRM_MELEE_PEEL_PROTECT_HP) && !healer->HasAura(R_FORBEARANCE) && att->getClass() != CLASS_DEATH_KNIGHT &&
            Cast(c, healer, k.allyProtect, "protect healer (physical)"))
            return true;
        if (k.freedomAlly && Slowed(healer) && Cast(c, healer, k.freedomAlly, "freedom on healer"))
            return true;
        if (c.now - s.lastPeelMs > uint32(Pm(c, PRM_MELEE_PEEL_CD_MS)))
        {
            bool fear = k.ccShort == W_INTIMIDATE;
            if (k.ccShort && att != tgt && BtPvp::DrAllows(att, Rank(c, k.ccShort)) && !(fear && FearImmune(att)) &&
                CastM(c, att, k.ccShort, "peel cc"))
            {
                s.lastPeelMs = c.now;
                return true;
            }
            if (k.slowMelee && !Slowed(att) && !att->HasAura(A_HOF) && !SnareImmune(c, att, k.slowMelee) && CastM(c, att, k.slowMelee, "peel snare"))
            {
                s.lastPeelMs = c.now;
                return true;
            }
            if (k.slowRanged && !Slowed(att) && !att->HasAura(A_HOF) && !SnareImmune(c, att, k.slowRanged) && CastM(c, att, k.slowRanged, "peel snare (ranged)"))
            {
                s.lastPeelMs = c.now;
                return true;
            }
            if (k.gapPull && Dist(bot, att) > 8.0f && Hp(healer) < 50.0f && CastM(c, att, k.gapPull, "peel grip"))
            {
                s.lastPeelMs = c.now;
                return true;
            }
        }
        // peel by pressure: our healer is in trouble, hit its attacker for a few seconds (not while the master's
        // ordered target is up - the order wins over our own swap)
        if (!c.order && hh < Pm(c, PRM_MELEE_PEEL_PRESSURE_HP) && att != tgt && Dist(bot, att) < 30.0f && !InBreakableCc(att) && !DamageImmune(att))
        {
            s.swapTo = att->GetGUID();
            s.swapUntil = c.now + 4000;
            Act(c, "swap onto healer's attacker");
        }
        return false;
    }

    // Kill window: CC the enemy healer (walking a few yards to it if needed). Returns true when it acted / moved.
    bool HealerCcSwap(Ctx& c, Kit const& k, Player* tgt)
    {
        Player* bot = c.bot;
        // no enemy healer (e.g. Ret + DK): the off-target is CC'd instead while we burst the kill target
        Player* eh = EnemyHealer(c);
        if (!eh && c.enemies.size() == 2)
            eh = c.enemies[0] == tgt ? c.enemies[1] : c.enemies[0];
        // (team.shout_run: our Charge / Intercept stun on the healer is no reason to stop - the Shout goes on top of it)
        bool shoutRun = c.now < c.s->shoutRunUntil;
        if (!eh || eh == tgt || (!shoutRun && Controlled(eh)) || InBreakableCc(eh) || DamageImmune(eh))
            return false;
        for (uint32 cc : k.ccHealer)
        {
            if (!cc)
                continue;
            uint32 id = Rank(c, cc);
            if (!id || OnCd(bot, id) || !BtPvp::DrAllows(eh, id))
                continue;
            bool fear = cc == W_INTIMIDATE;
            // team.shout_run (arena R1b): the Shout is carried to the healer by Charge / Intercept. Before: a walk of up
            // to 12 yd at Hamstring speed towards a healer that keeps its distance - warrior mirror 2026-11-20/21: 1185
            // "to enemy healer (cc)" walks and 9 Shouts in 192 matches, each walk taken out of the kill window (target
            // below 45%, full rage). Retail 3.3.5 Arms: Charge in combat (Juggernaut) / Intercept, Shout, back.
            if (fear && bot->getClass() == CLASS_WARRIOR && Pm(c, PRM_TEAM_SHOUT_RUN) > 0.5f && !bot->duel && c.allies.size() > 1)
            {
                if (FearImmune(eh) || bot->HasAura(A_BLADESTORM))
                    continue;
                float d = Dist(bot, eh);
                // nobody else in the Shout's radius (it would run feared and our hits break it; DamageTarget then has
                // nothing to hit) - an enemy that is fear immune does not count
                bool other = false;
                for (Player* e : c.enemies)
                    if (e != eh && Dist(bot, e) < 9.0f && !FearImmune(e))
                        other = true;
                if (d <= 7.0f && Los(bot, eh))
                {
                    if (!other && CastM(c, eh, cc, "shout enemy healer (run)"))
                    {
                        c.s->shoutRunUntil = 0;
                        return true;
                    }
                    // not in the Shout's own reach yet (run in progress): the last step
                    if (!other && c.now < c.s->shoutRunUntil && !bot->IsWithinMeleeRange(eh) && !Rooted(bot))
                    {
                        SetState(c, St::HealerCc);
                        MoveTo(c, eh->GetPositionX(), eh->GetPositionY(), eh->GetPositionZ(), "to enemy healer (shout run)");
                        return true;
                    }
                    continue;
                }
                if (c.now < c.s->shoutRunUntil)
                {
                    // the gap closer went out and the healer stepped away: the last yards on foot
                    if (d < 14.0f && !Rooted(bot))
                    {
                        SetState(c, St::HealerCc);
                        MoveTo(c, eh->GetPositionX(), eh->GetPositionY(), eh->GetPositionZ(), "to enemy healer (shout run)");
                        return true;
                    }
                    continue;
                }
                if (d >= 8.5f && d <= 24.0f && Dist(eh, tgt) >= 9.0f && Los(bot, eh) && !Rooted(bot) && Hp(tgt) > 20.0f && Hp(bot) > 35.0f &&
                    bot->GetPower(POWER_RAGE) >= 250)
                    for (uint32 g : k.gapCloser)
                        if (g && CastM(c, eh, g, "gap closer to enemy healer (shout run)"))
                        {
                            c.s->shoutRunUntil = c.now + 2500;
                            c.s->lastGapMs = c.now;
                            return true;
                        }
                continue;
            }
            if (fear && (FearImmune(eh) || Dist(eh, tgt) < 12.0f))
                continue;  // the shout would fear our kill target too (and our damage breaks it)
            if (CastM(c, eh, cc, "cc enemy healer (kill window)"))
                return true;
            SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
            float r = si ? si->GetMaxRange(false, bot) : 5.0f;
            float d = Dist(bot, eh);
            if (d > r && d - r < Pm(c, PRM_MELEE_HEALERCC_WALK_YD) && Hp(tgt) > 15.0f)
            {
                SetState(c, St::HealerCc);
                MoveTo(c, eh->GetPositionX(), eh->GetPositionY(), eh->GetPositionZ(), "to enemy healer (cc)");
                return true;
            }
        }
        return false;
    }

    // Interrupt reflex with the warrior stance dance (Pummel is Berserker-only): heals / CC / long casts in reach.
    bool RogueSkipHealerCast(Ctx& c, Player* e, Spell* sp);  // SpecRogue.h (rogue.owner bit 32)

    bool MeleeInterrupt(Ctx& c, Kit const& k)
    {
        if (!k.interrupt[0])
            return false;
        for (Player* e : c.enemies)
        {
            Spell* sp = e->GetCurrentSpell(CURRENT_GENERIC_SPELL);
            if (!sp)
                sp = e->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
            if (!sp)
                continue;
            SpellInfo const* esi = sp->GetSpellInfo();
            bool channel = esi->IsChanneled();
            if (!channel && (sp->GetCastTime() < 1000 || sp->GetCastTimeRemaining() < 200))
                continue;
            // arms.caster_lock bit 1: any cast >= 1 s of a non-melee enemy (a Pummel on Frostbolt locks the Frost school
            // for 4 s: no Nova / Ice Lance / Barrier / Deep Freeze; R1: 0 Pummels in 48 duels vs a Frost mage)
            bool lock = false;
            if (!IsHealerP(e) && !BtPvp::IsCcSpell(esi) && sp->GetCastTime() < 1800 && !channel)
            {
                lock = c.bot->getClass() == CLASS_WARRIOR && (uint32(Pm(c, PRM_ARMS_CASTER_LOCK)) & 1u) && !IsMeleeP(e);
                if (!lock)
                    continue;
            }
            if (RogueSkipHealerCast(c, e, sp))  // rogue.owner bit 32: a healer's damage cast keeps our Kick
                continue;
            if (ShamKickSave(c, e, esi))  // enh.r1 bit 1 (RoleRanged.h): Wind Shear kept for the heal
                continue;
            if (!MgKickGate(c, e, sp))  // mg.mode bit 4 (MindGames.h): early / late / save / skip
                continue;
            for (uint32 id : k.interrupt)
                if (id && CastM(c, e, id, lock ? "interrupt cast (lock)" : (IsHealerP(e) ? "interrupt heal" : "interrupt cast")))
                    return true;
        }
        return false;
    }

    // Owner request 2026-11-14: an enemy rogue Vanishes (or any enemy stealths mid-fight) next to a warrior with rage -> a
    // self-centred AoE pulls it out (area spells ignore stealth, a hostile hit removes it): Piercing Howl (Fury talent),
    // Thunder Clap when the stance allows it, else Demoralizing Shout. No stance swap. At most 2 tries per
    // disappearance, 1.5 s apart, and only while it is likely still in the radius: last seen <= 3 s ago, and its last
    // position plus 2.5 yd/s since then (a Vanish usually comes back at us for the opener) inside the radius.
    // Never next to our own breakable CC (the AoE would break it).
    bool WarriorAntiStealth(Ctx& c)
    {
        Player* bot = c.bot;
        if (bot->getClass() != CLASS_WARRIOR || c.hidden.empty())
            return false;
        BotState& s = *c.s;
        for (Ctx::Ghost const& g : c.hidden)
        {
            if (!g.p->IsAlive() || !g.p->HasStealthAura() || g.age > 3000)
                continue;
            uint64 key = g.p->GetGUID().GetRawValue();
            uint32 seenMs = c.now - g.age;
            if (s.asKey != key || s.asSeenMs != seenMs)
            {
                s.asKey = key;
                s.asSeenMs = seenMs;
                s.asTries = 0;
                s.asLastMs = 0;
            }
            if (s.asTries >= 2 || (s.asLastMs && c.now - s.asLastMs < 1500))
                continue;
            float d = bot->GetDistance(g.x, g.y, g.z) + 2.5f * float(g.age) / 1000.0f;
            uint32 form = bot->GetShapeshiftForm();
            for (uint32 first : {uint32(W_HOWL), uint32(W_THUNDERCLAP), uint32(W_DEMOSHOUT)})
            {
                // Vanish = Sanctuary: instant hostile spells within 400 ms of it are absorbed (Spell.cpp), and a pure-snare
                // Piercing Howl stayed ineffective up to ~1 s (Vanish Purge). as1/as2 replays: Thunder Clap / Demoralizing
                // Shout <= 0.3 s after the Vanish left it stealthed 9 of 13 times, from 0.43 s 0 of 10; Howl < 1 s 10 of 15,
                // later 1 of 15. So no try before 0.5 s, Howl from 1.1 s.
                if (g.age < 500 || (first == W_HOWL && g.age < 1100))
                    continue;
                uint32 id = Rank(c, first);
                if (!id || !Ready(c, id))
                    continue;
                SpellInfo const* si = sSpellMgr->GetSpellInfo(id);
                if (si->Stances && !(form && (si->Stances & (1u << (form - 1)))))
                    continue;
                float rad = si->GetEffect(EFFECT_0).CalcRadius(bot);
                if (rad <= 0.0f || d > rad)
                    continue;
                if (OurCcNear(c, rad + 2.0f))
                    return false;
                char const* what = first == W_HOWL ? "piercing howl (anti-stealth)"
                                 : first == W_THUNDERCLAP ? "thunder clap (anti-stealth)" : "demoralizing shout (anti-stealth)";
                if (Cast(c, bot, first, what))
                {
                    ++s.asTries;
                    s.asLastMs = c.now;
                    return true;
                }
            }
        }
        return false;
    }

    // dk.r1 (SpecDkUnholy.h): Death Grip kept for the Blink / root, the medallion kept for a stun
    bool DkGripHold(Ctx& c, Player* tgt);
    bool DkKeepMedallion(Ctx& c);

    void MeleeTick(Ctx& c, MeleeSpec const& sp)
    {
        Kit const& k = *sp.kit;
        Player* bot = c.bot;
        BotState& s = *c.s;
        if (bot->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
            return;
        // our CC on the target: hit through it when it is low / about to end (CcWindow.h)
        CcHitThrough ccHit(c, int32(Pm(c, PRM_CC_MELEE_LEAD_MS)));
        Player* tgt = MeleeTarget(c);

        // reflexes (off-GCD first) -------------------------------------------------------------------
        if (MeleeInterrupt(c, k))
            return;
        if (AntiFear(c, k))
            return;
        if (Casting(bot))
            return;

        // survival ---------------------------------------------------------------------------------
        if (MeleeSurvival(c, k))
            return;

        // peel for our healer ------------------------------------------------------------------------
        if (MeleePeel(c, k, tgt))
            return;
        if (TeamTick(c, k))
            return;
        tgt = MeleeTarget(c);  // a peel may have set a swap

        // an enemy just vanished / stealthed next to us: AoE it out (warrior)
        if (WarriorAntiStealth(c))
            return;
        // core.anti_restealth: DoT / ranged hit on a rogue that runs or is feared, AoE on a vanish (AntiRestealth.h)
        if (AntiRestealth(c))
            return;

        if (sp.Maintain && sp.Maintain(c, tgt))
            return;

        if (!tgt)
        {
            // nothing to hit (immune / in our CC): stay closest, break the immunity if we can
            PetAttack(c, nullptr);
            if (bot->GetVictim())
                bot->AttackStop();
            // our own CC on the enemy: bandage / heal / rebuff / stay on it instead of standing (CcWindow.h)
            if (CcWindowTick(c, true))
            {
                SetState(c, St::Approach);
                return;
            }
            Player* closest = nullptr;
            for (Player* e : c.enemies)
                if (!closest || Dist(bot, e) < Dist(bot, closest))
                    closest = e;
            if (closest && k.immunityBreak && (closest->HasAura(A_DIVINE_SHIELD) || closest->HasAura(A_ICE_BLOCK)) &&
                CastM(c, closest, k.immunityBreak, "shattering throw"))
                return;
            if (closest && !InBreakableCc(closest) && (Dist(bot, closest) > 10.0f || !Los(bot, closest)))
                MoveTo(c, closest->GetPositionX(), closest->GetPositionY(), closest->GetPositionZ(), "approach");
            else if (MovingNow(bot) && s.moving)
                StopMove(c);
            SetState(c, St::Approach);
            return;
        }

        bool killWindow = Hp(tgt) < Pm(c, PRM_MELEE_KILLWINDOW_HP);
        if (s.st != St::PeelMate || !MeleeOn(c, c.healer ? c.healer : bot, 6.0f))
            SetState(c, Hp(bot) < 35.0f ? St::Survive : St::Stick);

        // kill window: healer CC, burst, immunity break ---------------------------------------------------
        // team.shout_run: the warrior's Shout run has its own threshold and is finished once the gap closer is out
        bool ccWindow = killWindow;
        if (bot->getClass() == CLASS_WARRIOR && Pm(c, PRM_TEAM_SHOUT_RUN) > 0.5f && !bot->duel && c.allies.size() > 1)
            ccWindow = Hp(tgt) < Pm(c, PRM_TEAM_SHOUT_HP) || c.now < s.shoutRunUntil;
        if (ccWindow && HealerCcSwap(c, k, tgt))
            return;
        // kill-window stun on the kill target (Hammer of Justice); not into a stun immunity / full DR
        if (killWindow && k.stun && !Controlled(tgt) && !tgt->HasAura(D_IBF) && !PhysImmune(tgt) &&
            BtPvp::DrAllows(tgt, Rank(c, k.stun)) && Cast(c, tgt, k.stun, "stun kill target"))
            return;
        if (k.immunityBreak)
            for (Player* e : c.enemies)
                if ((e->HasAura(A_DIVINE_SHIELD) || e->HasAura(A_ICE_BLOCK)) && Dist(bot, e) < 28.0f &&
                    CastM(c, e, k.immunityBreak, "shattering throw (bubble)"))
                    return;

        float d = Dist(bot, tgt);
        bool inMelee = bot->IsWithinMeleeRange(tgt);

        // stick: gap closers, snares, freedom ------------------------------------------------------------
        // (arms.r3 AR_GAP: the second closer is not thrown after the first)
        if (!inMelee && c.now - s.lastGapMs > 800 && !(ArmsR3(c, AR_GAP) && c.now - s.lastGapMs < 3000 && d < 12.0f))
        {
            for (uint32 g : k.gapCloser)
                if (g && d > Pm(c, PRM_MELEE_GAP_MIN_YD) && CastM(c, tgt, g, "gap closer"))
                {
                    s.lastGapMs = c.now;
                    return;
                }
            // Death Grip: the target runs (unslowed, not on us) or sits out of our reach
            if (k.gapPull && d > 9.0f && (!Slowed(tgt) || d > 15.0f) && !tgt->HasAura(A_DETERRENCE) && !DkGripHold(c, tgt) &&
                Cast(c, tgt, k.gapPull, "death grip (stick)"))
            {
                s.lastGapMs = c.now;
                return;
            }
        }
        if (k.freedomSelf && Slowed(bot) && (!inMelee || (tgt->isMoving() && d > 3.0f)) && Cast(c, bot, k.freedomSelf, "freedom self"))
            return;
        // v106: Escape Artist (gnome) off a root / snare while the target is out of reach; the medallion off a root when
        // the kill target is low and runs (the old Arms used Escape Artist 0.3 per duel, the brain never)
        if (!inMelee && Slowed(bot) && d > 6.0f && bot->HasSpell(ESCAPE_ARTIST) && !bot->HasSpellCooldown(ESCAPE_ARTIST) &&
            bot->CastSpell(bot, ESCAPE_ARTIST, false) == SPELL_CAST_OK)
        {
            Act(c, "escape artist");
            return;
        }
        if (!inMelee && Rooted(bot) && d > 8.0f && Hp(tgt) < Pm(c, PRM_MELEE_ROOT_MEDAL_TGT_HP) && Hp(bot) > 35.0f && UseMedallion(c, "root, kill target low"))
            return;
        // ladder fix (Arms vs Surv hunter 0-16: 26% of the duel in melee, 63% snared at 5-10 yd; vs Fire mage rooted 8-12 s
        // at 8 yd with full rage): against a kiting ranged / caster target, break a root that still holds > 2 s, or a
        // snare that has kept us out of reach for 2.5 s, with the PvP trinket / Every Man for Himself
        // arms.caster_lock bit 4: Bladestorm as the root break next to a caster (it removes roots / snares and makes us
        // immune to Frost Nova / Deep Freeze / Psychic Scream for 6 s) - ahead of the medallion
        if (k.burst[0] == W_BLADESTORM && (uint32(Pm(c, PRM_ARMS_CASTER_LOCK)) & 4u) && !IsMeleeP(tgt) && Rooted(bot) &&
            d <= 7.0f && !DamageImmune(tgt) && !PhysImmune(tgt) && !OurCcNear(c, 10.0f))
        {
            bool held = false;
            for (AuraEffect const* eff : bot->GetAuraEffectsByType(SPELL_AURA_MOD_ROOT))
                if (eff->GetBase()->GetDuration() > 1500)
                    held = true;
            if (held && CastM(c, bot, W_BLADESTORM, "bladestorm (root break)"))
                return;
        }
        // arms.caster_lock bit 2: Piercing Howl (10 yd, no stance, cannot be dodged / parried) on an unsnared target that
        // is just out of reach - the 5-10 yd dead zone where Hamstring does not reach (R1: 20% of a Frost mage duel)
        // (R3, with the bit: not in the Charge / Intercept flight, right after it, or on a stunned / melee target - r3c
        // replays: Charge 3.3 s, Howl 3.8 s on the charge-stunned paladin, first Mortal Strike 5.4 s)
        bool const howlHold = IsMeleeP(tgt) || ForcedMove(c) || c.now - s.lastGapMs < 1500 || tgt->HasAuraType(SPELL_AURA_MOD_STUN);
        if (k.slowAoe == W_HOWL && !howlHold && (uint32(Pm(c, PRM_ARMS_CASTER_LOCK)) & 2u) && !inMelee && d <= 9.0f && !Slowed(tgt) &&
            !tgt->HasAura(A_HOF) && !tgt->HasAura(A_BLADESTORM) && !DamageImmune(tgt) && !InBreakableCc(tgt) && Los(bot, tgt) &&
            !OurCcNear(c, 12.0f) && !SnareImmune(c, tgt, W_HOWL) && CastM(c, bot, W_HOWL, "piercing howl (kiter)"))
            return;
        // arms.r3 AR_SHOUT: a lone caster kites us inside 8 yd (we are snared / rooted, it is out of reach): Intimidating
        // Shout - the targeted enemy cowers on the spot for 8 s. We walk up, bandage, and hit as the fear ends (CcWindow).
        // r3a duels vs a Frost mage: 5-8 yd for 5.5 s and 8-25 yd for 14 s of 36 s, 0 Shouts before 35% health.
        if (ArmsR3(c, AR_SHOUT) && c.enemies.size() == 1 && !IsMeleeP(tgt) && !inMelee && d <= 7.0f && Slowed(bot) &&
            !bot->HasAura(A_BLADESTORM) && !FearImmune(tgt) && !DamageImmune(tgt) && !InBreakableCc(tgt) && !Controlled(tgt) &&
            Los(bot, tgt) && !tgt->HasAura(Rank(c, W_REND), bot->GetGUID()) && BtPvp::DrAllows(tgt, Rank(c, W_INTIMIDATE)) &&
            CastM(c, tgt, W_INTIMIDATE, "intimidating shout (kiter)"))
            return;
        if (!IsMeleeP(tgt) && !inMelee && d > 5.5f && d < 30.0f && Hp(tgt) > 15.0f)
        {
            bool held = false;
            if (Rooted(bot))
                for (AuraEffect const* eff : bot->GetAuraEffectsByType(SPELL_AURA_MOD_ROOT))
                    if (eff->GetBase()->GetDuration() > int32(Pm(c, PRM_MELEE_ROOT_TRINKET_MS)))
                        held = true;
            if (Slowed(bot) && !Rooted(bot))
            {
                if (!s.deadZoneSince)
                    s.deadZoneSince = c.now;
                held = held || c.now - s.deadZoneSince > uint32(Pm(c, PRM_MELEE_DEADZONE_MS));
            }
            else if (!Rooted(bot))
                s.deadZoneSince = 0;
            // fury.fable bit 2: a Frost mage's root is not trinketed (Fury R1: in 16 of 16 duels the medallion went on a
            // Frost Nova inside the first 8 s and the 5 s Deep Freeze 2 s later was sat out); Heroic Fury is the root break
            if (held && (FuryBits(c) & 2u) && tgt->getClass() == CLASS_MAGE)
                held = false;
            // arms.r3 AR_MAGE: the same for Arms
            if (held && ArmsR3(c, AR_MAGE) && tgt->getClass() == CLASS_MAGE)
                held = false;
            if (held && !DkKeepMedallion(c) && UseMedallion(c, "snare / root vs kiting target"))
            {
                s.deadZoneSince = 0;
                return;
            }
        }
        else
            s.deadZoneSince = 0;
        // keep the target snared (it cannot kite us); not on a target with Hand of Freedom / in our CC
        if (!Slowed(tgt) && !tgt->HasAura(A_HOF) && !InBreakableCc(tgt))
        {
            // ladder fix: not on a melee that is fighting us face to face - it does not run, the GCD belongs to the
            // rotation (brain Arms vs Prot: 7.8 Hamstrings and 2.4 Mortal Strikes per 42 s duel, 21k vs 44k damage,
            // 0-16); a melee that turned away / targets someone else still gets it
            bool meleeOnUs = IsMeleeP(tgt) && tgt->GetVictim() == bot && !tgt->isInBack(bot) && Hp(bot) > Pm(c, PRM_MELEE_SNARE_SELF_HP);
            // arms.ms_uptime: a standing target is not snared ahead of a Mortal Strike we could then not pay
            bool msFirst = k.slowMelee == W_HAMSTRING && !tgt->isMoving() && ArmsMsReserve(c, tgt, 10);
            // arms.r3 AR_HAM: a priest / paladin / shaman standing in melee is snared only with rage to spare
            if (k.slowMelee == W_HAMSTRING && ArmsR3(c, AR_HAM) && inMelee && !tgt->isMoving() && bot->GetPower(POWER_RAGE) < 450 &&
                (tgt->getClass() == CLASS_PRIEST || tgt->getClass() == CLASS_PALADIN || tgt->getClass() == CLASS_SHAMAN))
                msFirst = true;
            if (k.slowMelee == W_HAMSTRING && ArmsR3(c, AR_HAM) && inMelee && !tgt->isMoving() && Hp(tgt) < 20.0f)
                msFirst = true;
            if (k.slowMelee && inMelee && !meleeOnUs && !msFirst && !SnareImmune(c, tgt, k.slowMelee) && CastM(c, tgt, k.slowMelee, "snare (melee)"))
                return;
            if (k.slowRanged && (!inMelee || !IsMeleeP(tgt)) && !SnareImmune(c, tgt, k.slowRanged) && Cast(c, tgt, k.slowRanged, "snare (ranged)"))
                return;
        }
        // AoE snare when two enemies are on us / around us
        if (k.slowAoe && !OurCcNear(c, 12.0f))
        {
            int n = 0;
            for (Player* e : c.enemies)
                if (Dist(e, bot) <= 9.0f && !Slowed(e) && !e->HasAura(A_HOF))
                    ++n;
            if (n >= 2 && CastM(c, bot, k.slowAoe, "aoe snare"))
                return;
        }

        // attack + chase -----------------------------------------------------------------------------------
        MeleeOnTarget(c, tgt);
        PetAttack(c, tgt);
        Chase(c, tgt, "stick");

        // burst once engaged (v78: a 2v2 melee fight lasts ~40 s, the 2-3 min cooldowns go out on contact; the old AI
        // uses Avenging Wrath twice as often) - never AoE next to our breakable CC
        // v113 (Stage 3a): no big cooldown into an unused Divine Shield / Ice Block while the target is healthy (seen-cast
        // tracker + Forbearance); once it is used up, Avenging Wrath also goes out below 70% (not only in the kill window)
        bool immUp = EnemyImmunityUp(tgt);
        bool immDown = !immUp && (tgt->getClass() == CLASS_PALADIN || tgt->getClass() == CLASS_MAGE);
        // v116: the hold for an unused immunity is dropped (bench: warrior vs Ret world 31-1 -> 26-6, Bladestorm went out at
        // 18.6 s instead of 10.1 s; the old Ret bubbles low, a burst on a healthy paladin is not wasted)
        (void)immUp;
        // team.burst_hold (arena R1d, default 0 = off; value = enemy healer mana %). The burst went out on contact (v78:
        // "a 2v2 melee fight lasts ~40 s"). Now a healer fight lasts ~110 s and is decided when a healer runs dry -
        // warrior + Disc mirror 2026-11-20/21 (218 first deaths): the killer's first Bladestorm came 11 s after the first
        // hit (p25 10, p75 13) and was running in the 12 s before the kill in 5% of them; 1.05 Bladestorms per match.
        // With the switch the cooldowns of the kit wait while the enemy healer is free and above that mana, until: the
        // kill target is below team.burst_hold_hp, the healer is hard-CC'd / our target / dead, we are below 40%, or
        // team.burst_hold_s seconds after the first contact (never lost to the timer).
        if (inMelee && !s.engageMs)
            s.engageMs = c.now ? c.now : 1;
        bool burstHold = false;
        if (float lim = Pm(c, PRM_TEAM_BURST_HOLD); lim > 0.5f && !bot->duel && !c.world && c.allies.size() > 1 && s.engageMs &&
            c.now - s.engageMs < uint32(Pm(c, PRM_TEAM_BURST_HOLD_S) * 1000.0f) && Hp(tgt) >= Pm(c, PRM_TEAM_BURST_HOLD_HP) && Hp(bot) >= 40.0f)
            for (Player* e : c.enemies)
                if (IsHealerP(e) && e != tgt && e->getPowerType() == POWER_MANA && e->GetMaxPower(POWER_MANA) && HardCcLeft(e) < 1500 &&
                    float(e->GetPower(POWER_MANA)) * 100.0f > lim * float(e->GetMaxPower(POWER_MANA)))
                    burstHold = true;
        if (inMelee && !DamageImmune(tgt) && (killWindow || Hp(tgt) < Pm(c, PRM_MELEE_BURST_TGT_HP)))
            for (uint32 b : k.burst)
            {
                if (!b)
                    continue;
                if (burstHold)
                {
                    Act(c, "team: hold burst (enemy healer has mana)");
                    break;
                }
                if ((b == W_BLADESTORM) && OurCcNear(c, 10.0f))
                    continue;
                // arms.dodge_play bit 2: no Bladestorm into Evasion / Hand of Protection (6 s of dodged / immune hits)
                if (b == W_BLADESTORM && (uint32(Pm(c, PRM_ARMS_DODGE_PLAY)) & 2u) &&
                    (tgt->HasAura(5277) || tgt->HasAura(26669) || PhysImmune(tgt)))
                    continue;
                // fury.fable bit 8: Recklessness (+20% damage taken, 3 charges) only in the kill window, not on contact
                if (b == W_RECKLESS && (FuryBits(c) & 8u) && !killWindow)
                    continue;
                // arms.def bit 1: Recklessness (+20% damage taken) not below 80% nor with two enemies on us
                if (b == W_RECKLESS && (ArmsDefBits(c) & AD_RECK))
                {
                    int on = 0;
                    for (Player* e : c.enemies)
                        if (!Controlled(e) && (e->GetVictim() == bot || e->GetTarget() == bot->GetGUID()) && Dist(e, bot) < 30.0f)
                            ++on;
                    if (Hp(bot) < 80.0f || on >= 2)
                        continue;
                }
                // arms.ms_uptime: no berserker swap for Recklessness (rage drops to 25) with Mortal Strike coming up
                if (b == W_RECKLESS && bot->GetShapeshiftForm() != FORM_BERSERKERSTANCE && ArmsMsReserve(c, tgt, 1000))
                    continue;
                // arms.r3 AR_BURST: not into a damage reduction; Bladestorm right after a Mortal Strike; no berserker swap
                // for Recklessness with rage to lose
                if ((b == W_BLADESTORM || b == W_RECKLESS) && ArmsR3(c, AR_BURST) && !IsMeleeP(tgt))
                {
                    if (ArmsWallUp(tgt))
                        continue;
                    uint32 const msId = Rank(c, W_MORTAL);
                    if (b == W_BLADESTORM && msId && bot->GetSpellCooldownDelay(msId) < 3000)
                        continue;
                    if (b == W_RECKLESS && bot->GetShapeshiftForm() != FORM_BERSERKERSTANCE && bot->GetPower(POWER_RAGE) > 300)
                        continue;
                }
                // Avenging Wrath locks Divine Shield for 30 s (marker 61987): kill window only, and only healthy
                if (b == R_AVENGING && (bot->HasAura(R_FORBEARANCE) || Hp(bot) < 60.0f || !(killWindow || (immDown && Hp(tgt) < 70.0f))))
                    continue;
                // v82: with the bubble ready, Avenging Wrath only to finish (v80 mirror: 14 of 15 Ret deaths came
                // < 30 s after Avenging Wrath, 0 Divine Shields - the 61987 marker had locked it)
                if (b == R_AVENGING && k.immune && !OnCd(bot, Rank(c, k.immune)) && (Hp(tgt) > 30.0f || Hp(bot) < 70.0f))
                    continue;
                if (CastM(c, b == D_GARGOYLE ? (Unit*)tgt : (Unit*)bot, b, "burst (kill window)"))
                    return;
            }
        // v106: racial burst (Blood Fury / Berserking, off-GCD) with the kill window
        if (inMelee && killWindow && !DamageImmune(tgt))
        {
            for (uint32 id : BLOOD_FURY)
                if (bot->HasSpell(id) && !bot->HasSpellCooldown(id) && bot->CastSpell(bot, id, false) == SPELL_CAST_OK)
                    Act(c, "blood fury");
            if (bot->HasSpell(BERSERKING) && !bot->HasSpellCooldown(BERSERKING) && bot->CastSpell(bot, BERSERKING, false) == SPELL_CAST_OK)
                Act(c, "berserking");
        }

        if (sp.Tricks && sp.Tricks(c, tgt, killWindow))
            return;
        if (sp.Rotation)
            sp.Rotation(c, tgt, killWindow);
    }
}  // namespace BrainImpl
