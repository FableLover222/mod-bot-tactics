/*
 * mod-bot-tactics - PvP brain: Discipline priest = HEALER role + KIT_DISC + these hooks.
 */

namespace BrainImpl
{
    bool DispelUseful(Unit* u, bool friendly);

    // TEMP arena A/B team bits for Disc team play (outside Team.h's range); removed / folded in before a commit
    enum : uint32
    {
        TX_PSBURST = 1024,  // Pain Suppression on an ally under enemy burst below 65%
        TX_PI = 2048,       // Power Infusion on the partner's burst window
        TX_PEEL = 4096,     // Psychic Scream an enemy melee off the partner
        TX_FEARWARD = 8192, // Fear Ward on an ally vs warrior / priest / warlock
        TX_TRIAGE = 16384,     // (RoleHealer) heal target = the lowest ally in range and line of sight
        TX_ALLDISPEL = 32768,  // dispel hard CC off any ally, not only the first one
        TX_PRESHIELD = 65536,  // PW:Shield the ally the enemies are hitting before the damage lands
        TX_FOCUS = 131072,     // Inner Focus before a needed Penance
        TX_STUNPS = 262144,    // (BrainImpl) Pain Suppression on ourselves inside a stun, if the core allows it
        TX_THREAT = 524288,    // (BrainImpl) out of combat: shield up when an enemy player is within 30 yd
    };
    // arena: the team bits (".bench arena ... team="), plus disc.team everywhere (world groups, battlegrounds, duels)
    uint32 DiscTeamX(Ctx& c) { return (c.world ? 0u : TeamBits(c)) | uint32(Pm(c, PRM_DISC_TEAM)); }

    // an enemy shoots / casts at us or hits us (any range)
    bool AttackedByAny(Ctx& c)
    {
        for (Player* e : c.enemies)
            if ((e->GetVictim() == c.bot || e->GetTarget() == c.bot->GetGUID()) && !Controlled(e) && Dist(e, c.bot) < 41.0f)
                return true;
        return false;
    }

    // a magic root on us: a caster can still cast; only worth a dispel with a melee in reach (we must move)
    bool OnlyRootOrSnare(Unit* u)
    {
        for (auto const& kv : u->GetAppliedAuras())
        {
            SpellInfo const* si = kv.second->GetBase()->GetSpellInfo();
            if (si->Dispel != DISPEL_MAGIC || kv.second->IsPositive())
                continue;
            if (BtPvp::IsCcSpell(si) && !si->HasAura(SPELL_AURA_MOD_ROOT))
                return false;
            if (si->HasAura(SPELL_AURA_MOD_STUN) || si->HasAura(SPELL_AURA_MOD_FEAR) || si->HasAura(SPELL_AURA_MOD_SILENCE) ||
                si->HasAura(SPELL_AURA_MOD_CONFUSE) || si->HasAura(SPELL_AURA_MOD_PACIFY_SILENCE))
                return false;
        }
        return true;
    }

    // v129: a 1v1 against a healer (mirror, Holy paladin, Resto shaman): mana goes to damage, not to PoM on a healthy
    // self or to dispelling every DoT (Disc mirror v128: 11.7 PoM and 8.5 self dispels per round, 23k damage vs the
    // old priest's 73k from Smite / Holy Fire; the dampened end phase went to the side that had dealt the damage, 1-15)
    bool HealerDuel(Ctx& c)
    {
        return c.enemies.size() == 1 && IsHealerP(c.enemies[0]) &&
               !(Pm(c, PRM_HEALER_DUEL_FIX) > 0.5f && EnemyUnseen(c));
    }

    // disc.mana_floor (replay parena_20261124_205727: 9 Mana Burn, 8 Mind Blast, 5 SW:Pain before 142 s, 3% mana at
    // 135 s):
    // offensive filler waits for own mana above the floor while an enemy healer lives. Not in a plain 1v1 (damage is
    // what
    // ends it) and not on a target below 35% (the kill window).
    bool DiscFloorHold(Ctx& c, Player* t)
    {
        float const fl = Pm(c, PRM_DISC_MANA_FLOOR);
        if (fl <= 0.0f || c.enemies.empty() || ManaPct(c.bot) >= fl)
            return false;
        if (c.allies.size() == 1 && c.enemies.size() == 1 && !EnemyUnseen(c))
            return false;
        if (t && Hp(t) < 35.0f)
            return false;
        for (Player* e : c.enemies)
            if (IsHealerP(e))
                return true;
        return false;
    }

    // disc.mana_floor_burn: Mana Burn only with this much own mana (0 = no floor)
    bool DiscBurnFloorOk(Ctx& c)
    {
        float const fl = Pm(c, PRM_DISC_MANA_FLOOR_BURN);
        return fl <= 0.0f || ManaPct(c.bot) > fl;
    }

    // disc.oom_duel: the endgame with an empty bar - we are the last of our team, or only healers are left on both
    // sides
    bool DiscOomDuel(Ctx& c)
    {
        if (Pm(c, PRM_DISC_OOM_DUEL) < 0.5f || c.enemies.empty() || EnemyUnseen(c) ||
            ManaPct(c.bot) >= Pm(c, PRM_DISC_OOM_MANA))
            return false;
        if (c.allies.size() == 1)
            return true;
        for (Player* a : c.allies)
            if (!IsHealerP(a))
                return false;
        for (Player* e : c.enemies)
            if (!IsHealerP(e))
                return false;
        return true;
    }

    // v120: an enemy that dispels magic off itself (priest, paladin) takes our SW:Pain / Devouring Plague right away;
    // re-applying it every GCD (Disc mirror: 10 SW:P per round) burned our mana. Against those, one DoT per 8 s.
    bool DotNotWar(Ctx& c, Unit* t)
    {
        // (v135: a shaman Cleanse Spirits Devouring Plague away - Disc vs Resto shaman: 14 Plagues and 18 Cleanse Spirits
        // per round, the Disc OOM at 60 s)
        bool selfDispel = t->getClass() == CLASS_PRIEST || t->getClass() == CLASS_PALADIN || t->getClass() == CLASS_SHAMAN;
        return !selfDispel || c.now - c.s->lastDotMs > 8000;
    }

    // v118: an offensive Dispel Magic takes 2 random visible magic buffs. A worthwhile one among many (Frost mage:
    // Arcane Intellect, Ice / Molten Armor, Mana Shield, Ice Barrier, Icy Veins, Fingers of Frost) mostly missed it - the
    // priest re-dispelled the same Icy Veins up to 5 times (v117: 5.4 offensive dispels per round, mana gone by 100 s).
    // Dispel only with at least a 50% chance to take a worthwhile buff.
    bool EnemyDispelWorth(Unit* u)
    {
        if (!DispelUseful(u, false))
            return false;
        uint32 total = 0;
        uint32 worth = 0;
        // v120: priest buffs (Renew, PW:S, Inner Fire, PoM) only count as Spellstolen ones, on a mage. On an enemy priest
        // the brain dispelled every Renew / Shield it put up (Disc mirror: 11.5 dispels per round, OOM at 60 s, 0-16)
        bool stolen = u->getClass() == CLASS_MAGE;
        for (auto const& kv : *u->GetVisibleAuras())
        {
            Aura* a = kv.second->GetBase();
            SpellInfo const* si = a->GetSpellInfo();
            if (a->IsPassive() || si->Dispel != DISPEL_MAGIC || !kv.second->IsPositive())
                continue;
            ++total;
            uint32 id = si->Id;
            uint32 first = sSpellMgr->GetFirstSpellInChain(id);
            // (v124: no Sacred Shield - a Holy paladin recasts it for free; Disc vs Holy pal: 16.6 dispels on it per round, OOM at 60 s)
            if (id == A_HOF || id == 1022 || id == 5599 || id == 10278 || id == 54428 || id == 6940 ||
                id == 10060 || id == 12472 || id == 29166 || id == 53563 ||
                (stolen && (first == 139 || first == 17 || first == 588 || id == 41635)) || (first == 11426 && u->GetHealthPct() < 50.0f))
                ++worth;
        }
        if (!worth)
            return false;
        if (total <= 2)
            return true;
        // P(at least one worthwhile of 2 picks) = 1 - C(total - worth, 2) / C(total, 2)
        uint32 rest = total - worth;
        float miss = float(rest * (rest > 0 ? rest - 1 : 0)) / float(total * (total - 1));
        return miss <= 0.5f;
    }

    // disc.team_dispel (arena R1b): the kill target a teammate is hitting carries heal buffs - PW:Shield (its Weakened
    // Soul blocks the next one for 15 s), Renew, Prayer of Mending, Divine Aegis, druid HoTs, Earth Shield, Riptide. Warrior
    // + Disc mirror 2026-11-20/21 (384 team games): 6.0 PW:Shield, 4.1 Renew, 7.2 Prayer of Mending per match on the
    // DPS and 0.1 offensive dispels; the healers are never attacked or CC'd, so the buffs are the only thing to take.
    // Retail 3.3.5: Dispel Magic takes 2 magic buffs for 12% of base mana, PW:Shield costs 23%. The 50% rule of
    // EnemyDispelWorth holds (static buffs dilute the picks until they are gone too).
    bool TeamDispelWorth(Unit* u)
    {
        uint32 total = 0;
        uint32 worth = 0;
        for (auto const& kv : *u->GetVisibleAuras())
        {
            Aura* a = kv.second->GetBase();
            SpellInfo const* si = a->GetSpellInfo();
            if (a->IsPassive() || si->Dispel != DISPEL_MAGIC || !kv.second->IsPositive())
                continue;
            ++total;
            if (a->GetDuration() >= 0 && a->GetDuration() < 2500)
                continue;
            uint32 first = sSpellMgr->GetFirstSpellInChain(si->Id);
            switch (first)
            {
                case 17:     // Power Word: Shield
                case 139:    // Renew
                case 33076:  // Prayer of Mending
                case 47753:  // Divine Aegis
                case 33206:  // Pain Suppression
                case 10060:  // Power Infusion
                case 774:    // Rejuvenation
                case 8936:   // Regrowth
                case 33763:  // Lifebloom
                case 48438:  // Wild Growth
                case 974:    // Earth Shield
                case 61295:  // Riptide
                case 1044:   // Hand of Freedom
                case 1022:   // Hand of Protection
                case 6940:   // Hand of Sacrifice
                    ++worth;
                    break;
                default:
                    if (si->Id == 41635)  // Prayer of Mending (the aura on the target)
                        ++worth;
                    break;
            }
        }
        if (!worth)
            return false;
        if (total <= 2)
            return true;
        uint32 rest = total - worth;
        float miss = float(rest * (rest > 0 ? rest - 1 : 0)) / float(total * (total - 1));
        return miss <= 0.5f;
    }

    bool DispelUseful(Unit* u, bool friendly)
    {
        for (auto const& kv : u->GetAppliedAuras())
        {
            SpellInfo const* si = kv.second->GetBase()->GetSpellInfo();
            if (si->Dispel != DISPEL_MAGIC)
                continue;
            if (friendly)
            {
                if (kv.second->IsPositive())
                    continue;
                if (BtPvp::IsCcSpell(si) || si->HasAura(SPELL_AURA_MOD_STUN) || si->HasAura(SPELL_AURA_MOD_FEAR) ||
                    si->HasAura(SPELL_AURA_MOD_SILENCE) || si->HasAura(SPELL_AURA_MOD_ROOT) ||
                    si->HasAura(SPELL_AURA_MOD_CONFUSE))
                    return true;
            }
            else
            {
                if (!kv.second->IsPositive())
                    continue;
                uint32 id = si->Id;
                if (id == A_HOF || id == 1022 || id == 5599 || id == 10278 || id == 54428 ||
                    id == 6940 || id == 10060 || id == 12472 || id == 29166 || id == 53563)
                    return true;
                // v116: our own buffs a mage Spellstole (Renew, PW:S, Inner Fire, PoM)
                uint32 first = sSpellMgr->GetFirstSpellInChain(id);
                if (u->getClass() == CLASS_MAGE && (first == 139 || first == 17 || first == 588 || id == 41635))
                    return true;
                // v117: Ice Barrier only when it shields a kill (below 50%); never Mana Shield - it burns the mage's own mana,
                // and a dispel war on it cost v116 21 Dispel Magics per round (Disc vs Frost mage 1-27, 17 of 32 over 120 s)
                if (first == 11426 && u->GetHealthPct() < 50.0f)
                    return true;
            }
        }
        return false;
    }

    // A friendly dispel of only a root / snare (Frost Nova, Frostbite) on a ranged partner nobody is in melee with is
    // not worth 14% base mana (mage + Disc 2v2 mirror: ~16 partner dispels per match, both priests OOM by ~120 s and
    // 9 of 16 matches went to the 300 s timeout as a wand fight).
    bool PartnerDispelWorth(Ctx& c, Player* partner)
    {
        bool hard = false, root = false;
        for (auto const& kv : partner->GetAppliedAuras())
        {
            SpellInfo const* si = kv.second->GetBase()->GetSpellInfo();
            if (si->Dispel != DISPEL_MAGIC || kv.second->IsPositive())
                continue;
            if (BtPvp::IsCcSpell(si) || si->HasAura(SPELL_AURA_MOD_STUN) || si->HasAura(SPELL_AURA_MOD_FEAR) ||
                si->HasAura(SPELL_AURA_MOD_SILENCE) || si->HasAura(SPELL_AURA_MOD_CONFUSE))
            {
                if (!(si->HasAura(SPELL_AURA_MOD_ROOT) && !si->HasAura(SPELL_AURA_MOD_STUN) && !si->HasAura(SPELL_AURA_MOD_FEAR) &&
                      !si->HasAura(SPELL_AURA_MOD_SILENCE) && !si->HasAura(SPELL_AURA_MOD_CONFUSE)))
                    hard = true;
                else
                    root = true;
            }
            else if (si->HasAura(SPELL_AURA_MOD_ROOT))
                root = true;
        }
        if (hard)
            return true;
        if (!root)
            return false;
        return IsMeleeP(partner) || MeleeOn(c, partner, 10.0f) || Hp(partner) < 50.0f;
    }

    // v116: an enemy mage with Spellsteal in reach - our buffs are its buffs (matrix Disc vs Frost mage: 21.6 Spellsteals
    // per round on 11 PoM / 8 Renew / 6 PW:S, 0-12 with 4 timeouts)
    bool SpellStealer(Ctx& c)
    {
        for (Player* e : c.enemies)
            if (e->HasSpell(30449) && !Controlled(e) && Dist(c.bot, e) < 40.0f)
                return true;
        return false;
    }

    // Disc R1 (disc.guard): EnemyBursting plus the cooldowns its list lacks (The Beast Within, Elemental Mastery, Cold
    // Blood, Starfall, Presence of Mind, Unbreakable Armor, Dancing Rune Weapon)
    bool GuardBurst(Unit* e)
    {
        if (EnemyBursting(e))
            return true;
        static uint32 const more[] = {34471, 16166, 14177, 48505, 53199, 53200, 53201, 12043, 51271, 49028};
        for (uint32 id : more)
            if (e->HasAura(id))
                return true;
        return false;
    }

    // Disc R1 (disc.guard bits 1 / 2): keep the partner alive BEFORE it is low. The old rules save at 35% (Pain
    // Suppression) or at 65% under a burst aura; an ally in a stun (Kidney Shot, HoJ, Deep Freeze) has no defensive of its
    // own and the stun is the enemy's kill attempt. bit 1: an ally hard-CC'd >= 1.5 s with an enemy on it - PW:S at once
    // (no mana / top-up gates), Pain Suppression below disc.guard_ps_hp. bit 2: the same for an ally an enemy with a
    // burst cooldown (GuardBurst) attacks. Never into an immunity or another wall.
    //
    // Disc R2 (bit 8, the stun answer). R1 replays, rogue + Disc mirror: 1042 stuns on the DPS partner that cost it HP
    // (average 78% -> 54%); the priest's first cast on the partner came within 1 s in 18%, within 2 s in 39%, never
    // inside the stun in 28%. In the first 1.5 s it was wanding (325x), finishing a Smite / Mind Blast / Holy Fire
    // (135x) or dry (242x): the partner started above 75% in 491 of the unanswered stuns, so no heal rule fired (Renew
    // at 75%, Flash Heal at 70%) and PW:S was on Weakened Soul. Bit 8 treats the stun itself as the trigger: our damage
    // cast is cancelled (RoleHealer, DiscGuardCancelCast), then PW:S, Prayer of Mending, Renew, Penance go on the
    // partner at once. Pain Suppression waste (R1 bit 1 spent it at 77% on any stun): with bit 8 a plain stun gets it
    // only below disc.guard_stun_ps_hp (50) and not through a fresh shield above 50%; guard_ps_hp (70) still applies
    // when the attacker has a burst cooldown running.
    bool DiscGuard(Ctx& c, uint32 gd)
    {
        Player* bot = c.bot;
        float psHp = Pm(c, PRM_DISC_GUARD_PS_HP);
        bool v2 = (gd & 8u) != 0;
        for (Player* a : c.allies)
        {
            if (a != bot && (Dist(bot, a) >= 40.0f || !Los(bot, a)))
                continue;
            uint32 dg = DiscAllyDanger(c, a);
            bool ccd = a != bot && (dg & 1u);
            bool burst = (dg & 2u) != 0;
            bool why1 = (gd & 9u) && ccd;
            bool why2 = (gd & 2u) && burst;
            if (!why1 && !why2)
                continue;
            bool shielded = a->HasAura(Rank(c, P_SHIELD));
            float limit = (v2 && !burst) ? std::min(psHp, Pm(c, PRM_DISC_GUARD_STUN_PS_HP)) : psHp;
            if (Hp(a) < limit && !(v2 && shielded && Hp(a) >= 50.0f) &&
                Cast(c, a, P_PAINSUP, why1 ? "guard: pain suppression (ally cc'd)" : "guard: pain suppression (burst)"))
                return true;
            if (!a->HasAura(P_WEAKSOUL) && !shielded &&
                Cast(c, a, P_SHIELD, why1 ? "guard: pw:shield (ally cc'd)" : "guard: pw:shield (burst)"))
                return true;
            if (v2 && why1)
            {
                bool pomUp = false;
                for (Player* p : c.allies)
                    if (p->HasAura(P_POM_BUFF))
                        pomUp = true;
                if (!pomUp && !SpellStealer(c) && Cast(c, a, P_POM, "guard: prayer of mending (ally cc'd)"))
                    return true;
                if (Hp(a) < 95.0f && !a->HasAura(Rank(c, P_RENEW), bot->GetGUID()) && Cast(c, a, P_RENEW, "guard: renew (ally cc'd)"))
                    return true;
                if (Hp(a) < 85.0f && CastSafe(c, 2000) && Cast(c, a, P_PENANCE, "guard: penance (ally cc'd)"))
                    return true;
            }
        }
        return false;
    }

    // ---- disc.trained (HEALER_SURVIVAL_R1.md) ----------------------------------------------------------------------
    // Bench 2026-11-25/26 (main bench, live41 params, rogue:0 + Disc + Frost vs Aff + UH + RSham, 104 matches): our Disc
    // died in 91% at 51 s on average, a DK on her 22 s per match. While trained she cast per minute 4.3 SW:Pain, 2.7
    // Devouring Plague, 1.0 wand, 0.4 Holy Fire / Mind Blast (DiscOffense from DiscHeal: "trained but healthy"), 2.75
    // PW:S on another ally, 0.16 Flash Heal on herself; Pain Suppression came at 0-39% in 40 of 48 casts. Vs Arms + UH +
    // HPal: 5.4 offensive Dispel Magic per trained minute. The owner's live 3v3 vs Arms + UH + HPal: Pure died at 30 / 41 s
    // in both losses. Here: a team fight (2+ allies), a free enemy melee within 6 yd hitting / targeting us.
    Player* DiscTrainedBy(Ctx& c, int* n = nullptr)
    {
        if (n)
            *n = 0;
        if (!uint32(Pm(c, PRM_DISC_TRAINED)) || c.world || c.allies.size() < 2)
            return nullptr;
        Player* bot = c.bot;
        Player* first = nullptr;
        for (Player* e : c.enemies)
            if (IsMeleeP(e) && !Controlled(e) && !InBreakableCc(e) && Dist(bot, e) <= 6.0f &&
                (e->GetVictim() == bot || e->GetTarget() == bot->GetGUID()))
            {
                if (!first)
                    first = e;
                if (n)
                    ++*n;
            }
        return first;
    }

    inline bool DiscTrainedBit(Ctx& c, uint32 bit) { return (uint32(Pm(c, PRM_DISC_TRAINED)) & bit) != 0; }

    // no enemy in our breakable CC (Polymorph, Blind, Sap, Repentance ...) within reach of our Scream
    bool DiscScreamSafe(Ctx& c)
    {
        for (Player* e : c.enemies)
            if (InBreakableCc(e) && Dist(c.bot, e) <= 9.0f)
                return false;
        return true;
    }

    // Psychic Scream (8 yd) on enemy melee m: also through our team's DoTs (bench: a dotted DK stays feared 2.9 s on
    // average, 104 Screams; the old rule waited for 40-55% HP)
    bool DiscTrainedScream(Ctx& c, Player* m, char const* why)
    {
        Player* bot = c.bot;
        uint32 sid = Rank(c, P_SCREAM);
        if (!sid || !Ready(c, sid) || Dist(bot, m) > 7.5f || FearImmune(m) || DamageImmune(m) || !BtPvp::DrAllows(m, sid) ||
            !DiscScreamSafe(c))
            return false;
        c.co->ccPending = m->GetGUID();
        c.co->ccPendingMs = c.now;
        return Cast(c, bot, P_SCREAM, why);
    }

    // disc.trained bits 1 / 2 / 4, from DiscEmergency. true = acted.
    bool DiscTrainedStep(Ctx& c)
    {
        Player* bot = c.bot;
        int n = 0;
        Player* m = DiscTrainedBy(c, &n);
        float const bh = Hp(bot);
        if (m && DiscTrainedBit(c, 2u))
        {
            float psHp = Pm(c, PRM_DISC_TRAINED_PS_HP) + (n >= 2 ? 15.0f : 0.0f);
            if (bh < psHp && !bot->HasAura(P_PAINSUP) && !DamageImmune(bot) &&
                Cast(c, bot, P_PAINSUP, "trained: pain suppression self"))
                return true;
            if (bh < Pm(c, PRM_DISC_TRAINED_SCREAM_HP) && DiscTrainedScream(c, m, "trained: psychic scream (melee on us)"))
                return true;
            if (bh < Pm(c, PRM_DISC_TRAINED_DP_HP) && Cast(c, bot, P_DESPERATE, "trained: desperate prayer"))
                return true;
        }
        if (m && DiscTrainedBit(c, 1u) && !bot->HasAura(P_WEAKSOUL) && !bot->HasAura(Rank(c, P_SHIELD)) &&
            Cast(c, bot, P_SHIELD, "trained: pw:shield self"))
            return true;
        // bit 4: a free enemy melee on a teammate below 70% within our Scream reach (TX_PEEL wants it below 60% and
        // without DoTs on the melee)
        if (DiscTrainedBit(c, 4u) && c.allies.size() >= 2 && !c.world)
            for (Player* e : c.enemies)
            {
                Unit* v = e->GetVictim();
                if (!v || v == bot || !IsMeleeP(e) || Controlled(e) || InBreakableCc(e) || v->GetTypeId() != TYPEID_PLAYER ||
                    Hp(v) >= 70.0f || std::find(c.allies.begin(), c.allies.end(), v) == c.allies.end())
                    continue;
                if (DiscTrainedScream(c, e, "trained: psychic scream (melee on ally)"))
                    return true;
            }
        return false;
    }

    // disc.trained bit 1: no damage, no enemy dispel while a melee trains us
    bool DiscTrainedHold(Ctx& c) { return DiscTrainedBit(c, 1u) && DiscTrainedBy(c) != nullptr; }

    // ---- disc.press (TEAM3V3_PURE_BLUE_R1.md) -----------------------------------------------------------------------
    // Owner 3v3 parena_20261126_125121 (vs Disc + MM + Ret): in 69 s Pure cast ~15 offensive GCDs (6 Mana Burn on their
    // Disc - "eco: mana burn (enemy healer)", 3 wand, 4 SW:Pain, Mind Blast, Shadowfiend) and ~14 heals on Red, who was the
    // one the hunter + Ret trained; Red died at 68.7 s. disc.trained only looks at a melee on HER. Here: any teammate with
    // 2+ enemies on it (PressCount, pets count), or below disc.press_hp with one.
    inline uint32 DiscPressBits(Ctx& c) { return uint32(Pm(c, PRM_DISC_PRESS)); }

    bool DiscPressHold(Ctx& c)
    {
        if (!(DiscPressBits(c) & 1u) || c.world || c.allies.size() < 2 || c.enemies.empty())
            return false;
        float const line = Pm(c, PRM_DISC_PRESS_HP);
        for (Player* a : c.allies)
            if (AllyPressed(c, a, line))
                return true;
        return false;
    }

    // disc.press bit 1: the Shadowfiend under pressure only when the mana is really needed
    bool DiscPressFiendOk(Ctx& c) { return !DiscPressHold(c) || ManaPct(c.bot) < Pm(c, PRM_DISC_PRESS_FIEND_MANA); }

    // disc.press bit 2: Psychic Scream when 2+ enemy melee units are on us (owner 3v3 parena_20261126_125445: Death Grip +
    // Charge at 6 s, then the DK, its ghoul (two Gnaw stuns) and the warrior on Pure; dead at 26 s with one Scream). The
    // ghoul is a pet - DiscTrainedBy / disc.focus count players only. Also through DoTs; not into our breakable CC.
    bool DiscPressScream(Ctx& c)
    {
        Player* bot = c.bot;
        if (!(DiscPressBits(c) & 2u) || c.world || c.allies.size() < 2 || Hp(bot) >= Pm(c, PRM_DISC_PRESS_SCREAM_HP))
            return false;
        uint32 const sid = Rank(c, P_SCREAM);
        if (!sid || !Ready(c, sid) || Controlled(bot) || !DiscScreamSafe(c))
            return false;
        int units = 0;
        bool fearable = false;
        Player* m = nullptr;
        for (Player* e : c.enemies)
        {
            if (!IsMeleeP(e) || Controlled(e) || InBreakableCc(e) || Dist(bot, e) > 7.5f ||
                (e->GetVictim() != bot && e->GetTarget() != bot->GetGUID()))
                continue;
            ++units;
            if (!FearImmune(e) && !DamageImmune(e) && BtPvp::DrAllows(e, sid))
            {
                fearable = true;
                if (!m)
                    m = e;
            }
        }
        for (Player* e : c.enemies)
            if (Pet* p = e->GetPet())
                if (p->IsAlive() && p->GetVictim() == bot && p->GetDistance(bot) <= 7.5f && !p->HasUnitState(UNIT_STATE_CONTROLLED))
                {
                    ++units;
                    fearable = true;
                }
        if (units < 2 || !fearable)
            return false;
        if (m)
        {
            c.co->ccPending = m->GetGUID();
            c.co->ccPendingMs = c.now;
        }
        return Cast(c, bot, P_SCREAM, "press: psychic scream (2+ melee on us)");
    }

    // disc.press bit 4: Fear Ward (6346: 3 min cooldown, absorbs one fear) back on cooldown in combat vs a fear comp. The
    // preparation cover (PrebuffTeam.h PbPriest) puts the first one up before the gates; owner 3v3 125121: it took their
    // Disc's first Scream at 31.3 s, the second Scream at 61.8 s feared Pure while Red died. Target: the pressed teammate a
    // fearer stands next to (priest / warrior within 10-12 yd, a warlock on it or near), else ourselves.
    bool DiscPressFearWard(Ctx& c)
    {
        Player* bot = c.bot;
        if (!(DiscPressBits(c) & 4u) || c.allies.size() < 2 || !bot->IsInCombat() || c.enemies.empty())
            return false;
        uint32 const fw = Rank(c, P_FEARWARD);
        if (!fw || !Ready(c, fw))
            return false;
        std::vector<Player*> fearers;
        for (Player* e : c.enemies)
            if (e->getClass() == CLASS_PRIEST || e->getClass() == CLASS_WARLOCK ||
                (e->getClass() == CLASS_WARRIOR && e->HasSpell(5246)))
                fearers.push_back(e);
        if (fearers.empty())
            return false;
        for (Player* a : c.allies)
            if (Hp(a) < 40.0f)
                return false;  // heals first
        Player* tgt = bot;
        float const line = Pm(c, PRM_DISC_PRESS_HP);
        for (Player* a : c.allies)
        {
            if (a == bot || a->HasAura(P_FEARWARD) || Dist(bot, a) >= 40.0f || !Los(bot, a) || !AllyPressed(c, a, line))
                continue;
            for (Player* f : fearers)
            {
                float const d = Dist(f, a);
                bool const isNear = f->getClass() == CLASS_WARLOCK ? (d <= 12.0f || f->GetTarget() == a->GetGUID()) : d <= (f->getClass() == CLASS_PRIEST ? 12.0f : 10.0f);
                if (isNear && !Controlled(f))
                    tgt = a;
            }
        }
        if (tgt->HasAura(P_FEARWARD))
            return false;
        return Cast(c, tgt, P_FEARWARD, tgt == bot ? "press: fear ward self" : "press: fear ward (pressed ally)");
    }

    // disc.trained bit 8: no Dispel Magic on a unit carrying Unstable Affliction (30108 and ranks; wowhead.com/wotlk/
    // spell=47843: a dispel silences the dispeller 5 s and deals damage). Dispel Magic takes a random magic debuff:
    // bench hs3 vs Aff + UH + RSham, 4.4-5.1 self dispels per match, 1.2-1.3 UA silences per match on our Disc - every
    // one of them at her own self dispel. An ally's hard CC (not a root / snare alone) is still worth it.
    bool DiscUaBlocksDispel(Ctx& c, Unit* u)
    {
        if (!DiscTrainedBit(c, 8u))
            return false;
        bool ua = false;
        for (auto const& kv : u->GetAppliedAuras())
            if (!kv.second->IsPositive() && sSpellMgr->GetFirstSpellInChain(kv.second->GetBase()->GetId()) == 30108)
                ua = true;
        if (!ua)
            return false;
        if (u == c.bot || OnlyRootOrSnare(u))
            return true;
        // bit 32 (TEAM3V3_PURE_BLUE_R1): on an ally only for a magic stun / fear / horror / Polymorph / charm with 4 s+
        // left - not a silence. Owner 3v3 parena_20261126_123150 (vs Sub + Aff + RSham): "dispel ally cc" (disc.team
        // TX_ALLDISPEL) on Blue at 61.9 s and 63.0 s for the felhunter's 3 s Spell Lock silence; the second one took his
        // Unstable Affliction and silenced Pure for 5 s (bit 8 counts a silence as hard CC).
        if (DiscTrainedBit(c, 32u))
        {
            for (auto const& kv : u->GetAppliedAuras())
            {
                Aura const* a = kv.second->GetBase();
                SpellInfo const* si = a->GetSpellInfo();
                if (kv.second->IsPositive() || si->Dispel != DISPEL_MAGIC || (a->GetDuration() >= 0 && a->GetDuration() < 4000))
                    continue;
                if (si->HasAura(SPELL_AURA_MOD_STUN) || si->HasAura(SPELL_AURA_MOD_FEAR) || si->HasAura(SPELL_AURA_MOD_CONFUSE) ||
                    si->HasAura(SPELL_AURA_MOD_CHARM) || si->HasAura(SPELL_AURA_MOD_POSSESS))
                    return false;
            }
            return true;
        }
        return false;
    }

    // disc.guard bit 8: a damage cast of ours (Smite, Holy Fire, Mind Blast, Mana Burn) is in progress and the partner
    // was just hard-CC'd with an enemy DPS on it: stop it when we have an answer (a shield, or a heal below 85%) and
    // the mana for it. A cast at a target below 25% is finished (the kill).
    bool DiscGuardCancelCast(Ctx& c, Spell* cur)
    {
        Player* bot = c.bot;
        if (bot->getClass() != CLASS_PRIEST || !(uint32(Pm(c, PRM_DISC_GUARD)) & 8u) || AiFactory::GetPlayerSpecTab(bot) != 0)
            return false;
        if (!cur || cur->GetSpellInfo()->IsPositive())
            return false;
        if (Unit* t = cur->m_targets.GetUnitTarget())
            if (t->GetHealthPct() < 25.0f)
                return false;
        if (bot->GetPower(POWER_MANA) * 100 < bot->GetMaxPower(POWER_MANA) * 6)
            return false;
        for (Player* a : c.allies)
        {
            if (a == bot || Dist(bot, a) >= 40.0f || !Los(bot, a) || !(DiscAllyDanger(c, a) & 1u))
                continue;
            if ((!a->HasAura(P_WEAKSOUL) && !a->HasAura(Rank(c, P_SHIELD))) || Hp(a) < 85.0f)
                return true;
        }
        return false;
    }

    // ---- Disc R2 (disc.regen): mana back in a safe window --------------------------------------------------------
    // R1 replays (1342 priests in the three mirrors): mana 76% at 40 s (after the Shadowfiend), 36-48% at 60 s, 9-18% at
    // 80 s, 2-5% from 100 s on; 25% (Arms), 31% (rogue), 48% (Unholy) of all priest samples are at <= 5% mana. The kit's
    // other mana tools were unused: Hymn of Hope (no cost, 3% of the bar per 2 s tick, +20% maximum mana while it
    // runs), drinking, a mana potion outside arenas.
    enum : uint32 { P_HYMN_HOPE = 64901 };

    // Nobody needs us for the next seconds: every ally at / above allyHp, none CC'd under attack or under an enemy
    // burst cooldown, no enemy DPS on us (victim or target, any range up to 41 yd); start: no enemy melee within 15 yd.
    bool DiscSafeWindow(Ctx& c, float allyHp, bool start)
    {
        Player* bot = c.bot;
        for (Player* a : c.allies)
            if (Hp(a) < allyHp || (a != bot && DiscAllyDanger(c, a)))
                return false;
        for (Player* e : c.enemies)
        {
            if (Controlled(e) || IsHealerP(e))
                continue;
            if ((e->GetVictim() == bot || e->GetTarget() == bot->GetGUID()) && Dist(e, bot) < 41.0f)
                return false;
            if (start && IsMeleeP(e) && Dist(e, bot) < 15.0f)
                return false;
        }
        return true;
    }

    // RoleHealer never cancels a positive channel (Penance). A Hymn of Hope of ours ends early when the window does:
    // an ally below disc.regen_abort_hp, an ally CC'd under attack / bursted, an enemy DPS on us, a melee kick in reach
    // (a kicked Hymn locks the Holy school). The ticks so far are kept, the Hymn has no mana cost.
    bool DiscRegenAbortChannel(Ctx& c, Spell* ch)
    {
        Player* bot = c.bot;
        if (bot->getClass() != CLASS_PRIEST || !(uint32(Pm(c, PRM_DISC_REGEN)) & 1u) || AiFactory::GetPlayerSpecTab(bot) != 0)
            return false;
        if (!ch || sSpellMgr->GetFirstSpellInChain(ch->GetSpellInfo()->Id) != P_HYMN_HOPE)
            return false;
        return !DiscSafeWindow(c, Pm(c, PRM_DISC_REGEN_ABORT_HP), false) || InterruptThreat(c, 600, true) != nullptr;
    }

    // A consumable in the bags that gives mana: drink = an aura that needs us seated (mana regeneration), else an
    // instant mana potion. Items banned in arenas are skipped there (the core checks that only for real clients).
    Item* DiscManaItem(Player* bot, bool drink, uint32& spellOut)
    {
        Item* best = nullptr;
        int32 bestAmt = -1;
        auto consider = [&](Item* it)
        {
            if (!it)
                return;
            ItemTemplate const* p = it->GetTemplate();
            if (p->Class != ITEM_CLASS_CONSUMABLE || p->RequiredLevel > bot->GetLevel())
                return;
            if (bot->InArena() && p->HasFlag(ITEM_FLAG_NOT_USEABLE_IN_ARENA))
                return;
            for (uint8 i = 0; i < MAX_ITEM_PROTO_SPELLS; ++i)
            {
                if (p->Spells[i].SpellId <= 0 || p->Spells[i].SpellTrigger != ITEM_SPELLTRIGGER_ON_USE)
                    continue;
                SpellInfo const* si = sSpellMgr->GetSpellInfo(p->Spells[i].SpellId);
                if (!si || bot->HasSpellCooldown(si->Id))
                    continue;
                bool seated = (si->AuraInterruptFlags & AURA_INTERRUPT_FLAG_NOT_SEATED) != 0;
                if (seated != drink)
                    continue;
                for (SpellEffectInfo const& eff : si->GetEffects())
                {
                    bool mana = drink ? ((eff.ApplyAuraName == SPELL_AURA_MOD_POWER_REGEN || eff.ApplyAuraName == SPELL_AURA_OBS_MOD_POWER ||
                                          eff.ApplyAuraName == SPELL_AURA_PERIODIC_ENERGIZE) && eff.MiscValue == int32(POWER_MANA))
                                      : (eff.Effect == SPELL_EFFECT_ENERGIZE && eff.MiscValue == int32(POWER_MANA) && si->CalcCastTime(bot) <= 0);
                    if (mana && eff.BasePoints > bestAmt)
                    {
                        bestAmt = eff.BasePoints;
                        best = it;
                        spellOut = si->Id;
                    }
                }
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

    // disc.regen bit 2: we sat down with a drink. Stay seated (no cast, no move) while the window holds and we are out of
    // combat; stand up when an ally drops below the middle of regen_safe_hp / regen_abort_hp, an enemy DPS turns to
    // us or comes within 20 yd in line of sight, or the bar is full.
    bool DiscRegenHold(Ctx& c)
    {
        BotState& s = *c.s;
        if (!s.drinkSpell)
            return false;
        Player* bot = c.bot;
        if (!bot->HasAura(s.drinkSpell))
        {
            s.drinkSpell = 0;
            return false;
        }
        bool stay = bot->GetPower(POWER_MANA) * 100 < bot->GetMaxPower(POWER_MANA) * 97 && !bot->IsInCombat() &&
                    DiscSafeWindow(c, (Pm(c, PRM_DISC_REGEN_SAFE_HP) + Pm(c, PRM_DISC_REGEN_ABORT_HP)) * 0.5f, false);
        if (stay)
            for (Player* e : c.enemies)
                if (!Controlled(e) && !IsHealerP(e) && Dist(e, bot) < 20.0f && Los(e, bot))
                    stay = false;
        if (stay)
            return true;
        bot->RemoveAurasDueToSpell(s.drinkSpell);
        if (bot->IsSitState())
            bot->SetStandState(UNIT_STAND_STATE_STAND);
        s.drinkSpell = 0;
        Act(c, "regen: stop drinking");
        return false;
    }

    // disc.regen, from the Heal step: below disc.regen_mana. bit 4: a mana potion below 30% (never in an arena, not in
    // a duel with the potion ban). In a safe window (DiscSafeWindow at disc.regen_safe_hp): bit 2 a drink when the core
    // has us out of combat; bit 1 Hymn of Hope when no interrupt can reach us within 3 s (the Shadowfiend first when it
    // is ready: it returns a share of the maximum mana the Hymn raises).
    bool DiscDuelDotFirst(Ctx& c);  // disc.duel bit 4 (below)

    bool DiscRegen(Ctx& c)
    {
        uint32 rg = uint32(Pm(c, PRM_DISC_REGEN));
        if (!rg)
            return false;
        Player* bot = c.bot;
        BotState& s = *c.s;
        float mana = 100.0f * bot->GetPower(POWER_MANA) / std::max<uint32>(1, bot->GetMaxPower(POWER_MANA));
        if (mana >= Pm(c, PRM_DISC_REGEN_MANA))
            return false;
        // disc.arena_pot (RSHAM_R5.md): the mana potion also in an arena, below disc.arena_pot_mana (Runic Mana Potion /
        // Injector carry no "not usable in arena" flag; the brain healers carried one and never drank it there)
        bool const arenaPot = bot->InArena() && Pm(c, PRM_DISC_ARENA_POT) > 0.5f && mana < Pm(c, PRM_DISC_ARENA_POT_MANA);
        if ((((rg & 4u) && mana < 30.0f && !bot->InArena()) || arenaPot) && bot->IsInCombat() && Hp(bot) > 50.0f &&
            !(bot->duel && Pm(c, PRM_CORE_NO_DUEL_POTIONS) > 0.5f) && c.now - s.lastPotionTryMs >= 2000)
        {
            s.lastPotionTryMs = c.now;
            uint32 sp = 0;
            if (Item* it = DiscManaItem(bot, false, sp))
                if (bot->CastSpell(bot, sp, false, it) == SPELL_CAST_OK)
                {
                    Act(c, "regen: mana potion");
                    return true;
                }
        }
        if (!(rg & 3u) || !DiscSafeWindow(c, Pm(c, PRM_DISC_REGEN_SAFE_HP), true))
            return false;
        if ((rg & 2u) && !bot->IsInCombat() && c.now - s.lastRegenTryMs >= 1500)
        {
            bool noEnemyNear = true;
            for (Player* e : c.enemies)
                if (!Controlled(e) && !IsHealerP(e) && Dist(e, bot) < 25.0f && Los(e, bot))
                    noEnemyNear = false;
            uint32 sp = 0;
            Item* it = noEnemyNear ? DiscManaItem(bot, true, sp) : nullptr;
            if (it)
            {
                s.lastRegenTryMs = c.now;
                if (MovingNow(bot))
                    StopMove(c);
                if (bot->CastSpell(bot, sp, false, it) == SPELL_CAST_OK)
                {
                    bot->SetStandState(UNIT_STAND_STATE_SIT);
                    s.drinkSpell = sp;
                    Act(c, "regen: drink");
                    return true;
                }
            }
        }
        if (rg & 1u)
        {
            uint32 hymn = Rank(c, P_HYMN_HOPE);
            if (hymn && Ready(c, hymn) && !InterruptThreat(c, 3000))
            {
                if (DiscDuelDotFirst(c))  // disc.duel bit 4
                    return true;
                Player* ft = DamageTarget(c);
                if (ft && !InBreakableCc(ft) && !SpellImmune(c, ft) && DiscPressFiendOk(c) && Cast(c, ft, P_FIEND, "regen: shadowfiend (before hymn)"))
                    return true;
                if (Cast(c, bot, P_HYMN_HOPE, "regen: hymn of hope"))
                    return true;
            }
        }
        return false;
    }

    // ---- disc.duel (DISC_DUEL_R1.md): a 1v1 against one enemy melee. Owner's duels vs his Assassination rogue: "if Pure
    // would use Fear on each cooldown, I would probably lose". Replays: 2 of 14 Screams into his Cloak, 15-33 s per duel
    // with the Scream ready and him in reach (our own SW:Pain / Devouring Plague blocked it: the fear holds ~1.7k damage,
    // a DoT tick is ~500), a Hymn of Hope channel during our fear left him free to restealth, Sap and bandage.
    Player* DiscDuelFoe(Ctx& c)
    {
        if (c.allies.size() != 1 || c.enemies.size() != 1 || EnemyUnseen(c))
            return nullptr;
        Player* e = c.enemies[0];
        return IsMeleeP(e) ? e : nullptr;
    }

    inline uint32 DiscDuelBits(Ctx& c) { return uint32(Pm(c, PRM_DISC_DUEL)); }

    bool DiscDuelStep(Ctx& c)
    {
        uint32 const dd = DiscDuelBits(c);
        if (!(dd & 3u))
            return false;
        Player* e = DiscDuelFoe(c);
        Player* bot = c.bot;
        uint32 const sid = Rank(c, P_SCREAM);
        if (!e || !sid || Controlled(bot))
            return false;
        float const d = Dist(bot, e);
        if (d > 7.5f || FearImmune(e) || DamageImmune(e) || !BtPvp::DrAllows(e, sid))
            return false;
        // bit 2: his Cloak ends within 1 s and the Scream is ready by then - no GCD now, the Scream goes the first tick after
        if (dd & 2u)
            if (Aura* cl = e->GetAura(31224))
            {
                int32 const left = cl->GetDuration();
                uint32 const cdLeft = OnCd(bot, sid) ? bot->GetSpellCooldownDelay(sid) : 0;
                if (left <= 1000 && int32(cdLeft) <= left + 200 && Hp(bot) > Pm(c, PRM_DISC_DUEL_HOLD_HP) && d <= 6.5f)
                {
                    c.co->ccPending = e->GetGUID();  // no DoT / Mind Blast on him meanwhile
                    c.co->ccPendingMs = c.now;
                    Act(c, "duel: gcd held for the scream (cloak ending)");
                    return true;
                }
            }
        // bit 1: Psychic Scream on cooldown (Cast / core.cloak_aoe keeps it out of the Cloak)
        if ((dd & 1u) && Ready(c, sid) && !e->HasAura(31224) && !InBreakableCc(e) && !Controlled(e))
        {
            c.co->ccPending = e->GetGUID();
            c.co->ccPendingMs = c.now;
            if (Cast(c, bot, P_SCREAM, "duel: psychic scream (on cooldown)"))
                return true;
        }
        return false;
    }

    // disc.duel bit 4: before a Hymn of Hope channel, SW:Pain on a lone stealth-class enemy (it cannot restealth with it)
    bool DiscDuelDotFirst(Ctx& c)
    {
        if (!(DiscDuelBits(c) & 4u) || c.allies.size() != 1 || c.enemies.size() != 1)
            return false;
        Player* e = c.enemies[0];
        if (!(e->getClass() == CLASS_ROGUE || e->getClass() == CLASS_DRUID) || SpellImmune(c, e) ||
            e->HasAura(Rank(c, P_SWP), c.bot->GetGUID()) || Dist(c.bot, e) > 30.0f || !Los(c.bot, e))
            return false;
        if (Cast(c, e, P_SWP, "duel: sw:pain (before hymn, anti-restealth)"))
        {
            c.s->lastDotMs = c.now;
            return true;
        }
        return false;
    }

    bool DiscEmergency(Ctx& c, Player* low, Player* onMe, Player* partner)
    {
        bool stealer = SpellStealer(c);
        Player* bot = c.bot;
        BotState& s = *c.s;
        float lh = Hp(low);
        bool lowAttacked = MeleeOn(c, low, 6.0f) != nullptr;
        if (lh < Pm(c, PRM_DISC_PAINSUP_HP) && Cast(c, low, P_PAINSUP, "pain suppression"))
            return true;
        if (DiscDuelStep(c))  // disc.duel bits 1 / 2 (DISC_DUEL_R1)
            return true;
        if (DiscTrainedStep(c))  // disc.trained (HEALER_SURVIVAL_R1)
            return true;
        if (DiscPressScream(c))  // disc.press bit 2 (TEAM3V3_PURE_BLUE_R1)
            return true;
        // disc.focus (Disc R3): we are the melee's target. Replay parena_20261119_154937 (Disc vs Assassination rogue):
        // 3 free GCDs in 11 s (PW:S after the trinket, Pain Suppression at 5%, Desperate Prayer), no Psychic Scream.
        uint32 const fx = uint32(Pm(c, PRM_DISC_FOCUS));
        bool const focused = fx && onMe && (onMe->GetVictim() == bot || onMe->GetTarget() == bot->GetGUID());
        bool const justBroke = s.lastBreakMs && c.now - s.lastBreakMs < 2500;
        // bit 1: Psychic Scream first - ahead of PW:S and without the 0.5 s announce - when we are hurt, it bursts, or we
        // just spent the trinket (the next stun cannot be broken; the fear is the only thing that stops it)
        if ((fx & 1u) && focused && Dist(bot, onMe) <= 7.5f && !FearImmune(onMe) && !InBreakableCc(onMe) && !DamageImmune(onMe) &&
            BtPvp::DrAllows(onMe, Rank(c, P_SCREAM)) &&
            (Hp(bot) < Pm(c, PRM_DISC_FOCUS_SCREAM_HP) || GuardBurst(onMe) || justBroke) &&
            (!BtPvp::HasDamageOverTime(onMe) || Hp(bot) < 55.0f || justBroke) && Rank(c, P_SCREAM) && Ready(c, Rank(c, P_SCREAM)))
        {
            c.co->ccPending = onMe->GetGUID();
            c.co->ccPendingMs = c.now;
            if (Cast(c, bot, P_SCREAM, "focus: psychic scream (melee on us)"))
                return true;
        }
        // bit 4: Pain Suppression on ourselves BEFORE the stun we cannot break (its Kidney Shot / Maim is ready and our
        // trinket is down) or under its burst cooldown (Cold Blood, Shadow Dance ...), not at 35% after it
        if ((fx & 4u) && focused && Hp(bot) < Pm(c, PRM_DISC_FOCUS_PS_HP) && !bot->HasAura(P_PAINSUP) && !DamageImmune(bot) &&
            (GuardBurst(onMe) || (StunFinisherReady(onMe) && !OwnBreakReady(bot))) &&
            Cast(c, bot, P_PAINSUP, "focus: pain suppression (self, before the stun)"))
            return true;
        if (uint32 gd = uint32(Pm(c, PRM_DISC_GUARD)) & 11u)
            if (DiscGuard(c, gd))
                return true;
        // TEMP Disc teammate arms (DiscTeamX: arena team bits, disc.team elsewhere); folded in once measured
        uint32 tb = DiscTeamX(c);
        if (tb & (TX_PSBURST | TX_PI | TX_PEEL | TX_FEARWARD | TX_ALLDISPEL | TX_PRESHIELD | TX_FOCUS))
        {
            auto reach = [&](Player* a) { return a == bot || (Dist(bot, a) < 40.0f && Los(bot, a)); };
            // TX_PSBURST: Pain Suppression on the ally an enemy bursts on (Recklessness, Avenging Wrath, Shadow Dance ...)
            // below 65% - before the damage lands (arena 2v2 baseline: PS 0.9 per match at 34% HP)
            if (tb & TX_PSBURST)
                for (Player* a : c.allies)
                    if (Hp(a) < 65.0f && reach(a))
                        for (Player* e : c.enemies)
                            if (e->GetVictim() == a && EnemyBursting(e) && Cast(c, a, P_PAINSUP, "pain suppression (enemy burst)"))
                                return true;
            // TX_ALLDISPEL: hard CC (Polymorph, Fear, HoJ, Freeze, roots on a melee) off ANY ally, not only the first one
            if ((tb & TX_ALLDISPEL) && lh > 25.0f)
                for (Player* a : c.allies)
                    if (a != bot && reach(a) && !DiscUaBlocksDispel(c, a) && DispelUseful(a, true) && PartnerDispelWorth(c, a) &&
                        Cast(c, a, P_DISPEL, "dispel ally cc"))
                        return true;
            // TX_PRESHIELD: shield the ally the enemies are hitting (most attackers first) whenever Weakened Soul allows
            if ((tb & TX_PRESHIELD) && ManaPct(bot) > 20.0f)
            {
                Player* best = nullptr;
                int bestOn = 0;
                for (Player* a : c.allies)
                {
                    if (!reach(a) || a->HasAura(P_WEAKSOUL) || a->HasAura(Rank(c, P_SHIELD)))
                        continue;
                    int on = 0;
                    for (Player* e : c.enemies)
                        if (e->GetVictim() == a || (e->GetTarget() == a->GetGUID() && !IsMeleeP(e)))
                            ++on;
                    if (on > bestOn || (on == bestOn && on && best && Hp(a) < Hp(best)))
                    {
                        best = a;
                        bestOn = on;
                    }
                }
                if (best && !(stealer && best == bot && Hp(bot) > 92.0f) && Cast(c, best, P_SHIELD, "pw:shield (focused ally)"))
                    return true;
            }
            // TX_PI: Power Infusion on an ally's burst window (its burst cooldown up or its target below 50%); baseline 0
            if ((tb & TX_PI) && lh > 40.0f)
                for (Player* a : c.allies)
                {
                    if (a == bot || !reach(a) || a->HasAura(10060) || IsHealerP(a))
                        continue;
                    // disc.mana_eco bit 16 (Disc R2): Power Infusion is spell haste and -20% mana cost - nothing for a
                    // warrior / rogue / DK / Ret (R1: 0.4-0.5 "power infusion (ally burst)" per match on melee partners,
                    // 16% of base mana and a GCD each)
                    if ((uint32(Pm(c, PRM_DISC_MANA_ECO)) & 16u) && (IsMeleeP(a) || a->getPowerType() != POWER_MANA))
                        continue;
                    Unit* v = a->GetVictim();
                    bool window = EnemyBursting(a) || (v && v->GetTypeId() == TYPEID_PLAYER && Hp(v) < 50.0f && !DamageImmune(v));
                    if (window && Cast(c, a, 10060, "power infusion (ally burst)"))
                        return true;
                }
            // (TX_PI alone: Power Infusion on ourselves - faster, cheaper heals when we are the one dropping, or the
            // damage race in a 1v1 with the target below 60%; audit: Disc PI 0.08 per fight vs old AI 0.85)
            // (disc.focus bit 4: not while a free melee is on us - the 15 s then run out in its stuns; below, it is cast
            // right before a Penance on ourselves instead)
            if ((tb & TX_PI) && !bot->HasAura(10060) && !((fx & 4u) && focused) &&
                (Hp(bot) < 50.0f || (c.allies.size() == 1 && c.enemies.size() == 1 && Hp(c.enemies[0]) < 60.0f)) &&
                Cast(c, bot, 10060, "power infusion (self)"))
                return true;
            // disc.mana_eco bit 16: ... on ourselves when the heavy healing starts (an ally below 60%, we below 80% mana):
            // 15 s of heals at -20% cost and +20% haste
            if ((tb & TX_PI) && (uint32(Pm(c, PRM_DISC_MANA_ECO)) & 16u) && !bot->HasAura(10060) && lh < 60.0f &&
                bot->GetPower(POWER_MANA) * 100 < bot->GetMaxPower(POWER_MANA) * 80 &&
                Cast(c, bot, 10060, "eco: power infusion (self, healing)"))
                return true;
            // TX_FOCUS: Inner Focus (no GCD) right before a needed big heal (audit: 0.00-0.09 per fight vs old AI 0.4-1.0)
            if ((tb & TX_FOCUS) && lh < 55.0f && Rank(c, 14751) && Ready(c, Rank(c, 14751)) && Ready(c, Rank(c, P_PENANCE)))
                Cast(c, bot, 14751, "inner focus (before penance)");
            // TX_PEEL: an enemy melee on an ally in our Scream reach while the ally drops: fear it off (baseline 0.06
            // Screams per match - only for a melee on ourselves)
            if (tb & TX_PEEL)
                for (Player* e : c.enemies)
                {
                    Unit* v = e->GetVictim();
                    if (!v || v == bot || !IsMeleeP(e) || Dist(bot, e) > 7.5f || v->GetTypeId() != TYPEID_PLAYER || Hp(v) >= 60.0f)
                        continue;
                    if (std::find(c.allies.begin(), c.allies.end(), v) != c.allies.end() && !FearImmune(e) && !InBreakableCc(e) &&
                        !DamageImmune(e) && BtPvp::DrAllows(e, Rank(c, P_SCREAM)) && Cast(c, bot, P_SCREAM, "psychic scream (peel ally)"))
                        return true;
                }
            // TX_FEARWARD: Fear Ward on an ally (most attacked) while an enemy warrior / priest / warlock is in the fight
            if ((tb & TX_FEARWARD) && Rank(c, P_FEARWARD))
            {
                bool fearer = false;
                for (Player* e : c.enemies)
                    if (e->getClass() == CLASS_WARRIOR || e->getClass() == CLASS_PRIEST || e->getClass() == CLASS_WARLOCK)
                        fearer = true;
                if (fearer)
                    for (Player* a : c.allies)
                        if (a != bot && reach(a) && !a->HasAura(Rank(c, P_FEARWARD)) && Cast(c, a, P_FEARWARD, "fear ward ally"))
                            return true;
            }
        }
        if (DiscPressFearWard(c))  // disc.press bit 4 (TEAM3V3_PURE_BLUE_R1)
            return true;
        // v114: Desperate Prayer (instant self heal) and the racial / potion sustain when we are the low one
        // disc.focus bit 2 (self-heal order while a melee is on us and we are the low one): PW:S, Penance (first bolt
        // lands on cast), Desperate Prayer from disc.focus_desperate_hp (45 before, and ahead of the shield), Renew,
        // Inner Focus + Flash Heal when Penance is down and no kick can reach the cast
        if ((fx & 2u) && focused && low == bot)
        {
            float const bh = Hp(bot);
            if (bh < Pm(c, PRM_DISC_SHIELD_SELF_HP) && !bot->HasAura(P_WEAKSOUL) && Cast(c, bot, P_SHIELD, "focus: pw:shield self"))
                return true;
            if (bh < Pm(c, PRM_DISC_FOCUS_DESPERATE_HP))
            {
                if ((fx & 4u) && (tb & TX_PI) && !bot->HasAura(10060) && bh < 50.0f && Ready(c, Rank(c, P_PENANCE)) &&
                    Cast(c, bot, 10060, "focus: power infusion (before penance)"))
                    return true;
                if (Cast(c, bot, P_PENANCE, "focus: penance self"))
                    return true;
                if (Cast(c, bot, P_DESPERATE, "focus: desperate prayer"))
                    return true;
            }
            if (bh < 90.0f && !bot->HasAura(Rank(c, P_RENEW), bot->GetGUID()) && Cast(c, bot, P_RENEW, "focus: renew self"))
                return true;
            if (bh < Pm(c, PRM_DISC_FOCUS_DESPERATE_HP) && CastSafe(c, 1600))
            {
                if (bh < 45.0f && Rank(c, 14751) && Ready(c, Rank(c, 14751)) && Ready(c, Rank(c, P_FLASH)))
                    Cast(c, bot, 14751, "focus: inner focus (before flash)");
                if (Cast(c, bot, P_FLASH, "focus: flash heal self"))
                    return true;
            }
        }
        if (Hp(bot) < Pm(c, PRM_DISC_DESPERATE_HP) && Cast(c, bot, P_DESPERATE, "desperate prayer"))
            return true;
        if (RacialSustain(c, onMe != nullptr || Hp(bot) < 35.0f))
            return true;
        if (onMe && Hp(bot) < Pm(c, PRM_DISC_SHIELD_SELF_HP) && !bot->HasAura(P_WEAKSOUL) && Cast(c, bot, P_SHIELD, "pw:shield self"))
            return true;
        // rogue-priest fix: a ranged attacker on us - shield on cooldown like a player (Rapture refunds mana); ladder 2 Disc vs
        // Frost mage 3-13: shields only below 80%, the Deep Freeze burst took 89 -> 51% through no absorb
        if (!onMe && (!stealer || Hp(bot) < Pm(c, PRM_DISC_SHIELD_STEALER_HP)) && !bot->HasAura(P_WEAKSOUL) &&
            !bot->HasAura(Rank(c, P_SHIELD)) && AttackedByAny(c) && Cast(c, bot, P_SHIELD, "pw:shield self (attacked)"))
            return true;
        // no fear on a unit carrying a DoT / bleed (ours: Piercing Shots, Serpent Sting): it breaks at once,
        // unless we are low and need the seconds anyway
        if (onMe && Dist(bot, onMe) <= 7.0f && !FearImmune(onMe) && !InBreakableCc(onMe) &&
            (!BtPvp::HasDamageOverTime(onMe) || Hp(bot) < 40.0f) &&
            BtPvp::DrAllows(onMe, Rank(c, P_SCREAM)) && (Hp(bot) < 85.0f || c.now - s.stSince > 1500))
        {
            // announce the fear so the hunter stops shooting the target (in-flight shots break it), then fear
            // ~0.5 s later; at low HP fear at once
            uint32 sid = Rank(c, P_SCREAM);
            if (sid && Ready(c, sid))
            {
                bool announced = c.co->ccPending == onMe->GetGUID() && c.now - c.co->ccPendingMs < 1500;
                if (!announced)
                {
                    c.co->ccPending = onMe->GetGUID();
                    c.co->ccPendingMs = c.now;
                    Act(c, "announce scream");
                }
                if ((announced && c.now - c.co->ccPendingMs >= 500) || Hp(bot) < 45.0f)
                    if (Cast(c, bot, P_SCREAM, "psychic scream peel"))
                        return true;
            }
        }
        // v116: Scream a caster in reach too (a Frost mage after its Nova / Blink in, a caster in our face)
        if (!onMe)
            for (Player* e : c.enemies)
                if (!IsMeleeP(e) && Dist(bot, e) <= 7.5f && !FearImmune(e) && !InBreakableCc(e) && !DamageImmune(e) &&
                    BtPvp::DrAllows(e, Rank(c, P_SCREAM)) && Cast(c, bot, P_SCREAM, "psychic scream (caster in reach)"))
                    return true;
        if (onMe && Rank(c, P_FEARWARD) && !bot->HasAura(Rank(c, P_FEARWARD)) && IsMeleeP(onMe) &&
            onMe->getClass() == CLASS_WARRIOR && Cast(c, bot, P_FEARWARD, "fear ward self"))
            return true;
        // friendly dispel of hard CC on the partner (HoJ, Repentance, Polymorph, Fear, root)
        if (partner && Hp(low) > 25.0f && !DiscUaBlocksDispel(c, partner) && DispelUseful(partner, true) && PartnerDispelWorth(c, partner) &&
            Cast(c, partner, P_DISPEL, "dispel partner cc"))
            return true;
        // (rogue-priest fix: a root alone only with a melee in reach - Disc vs Frost mage: 3.4 root self dispels per duel at 22 yd)
        if (!Controlled(bot) && !DiscUaBlocksDispel(c, bot) && DispelUseful(bot, true) &&
            (!OnlyRootOrSnare(bot) || MeleeOn(c, bot, 10.0f)) && Cast(c, bot, P_DISPEL, "dispel self"))
            return true;
        // v122: enemy DoTs on us. Dispel Magic takes 2 magic DoTs (SW:Pain, Vampiric Touch, Corruption, Immolate ...; never
        // Unstable Affliction: its dispel silences us); Abolish Disease on Devouring Plague. Disc vs Shadow was 0-16 with
        // no dispel on ourselves at all.
        if (!Controlled(bot))
        {
            uint32 magicDots = 0;
            bool disease = false;
            bool dotClass = false;  // a real DoT caster (priest / warlock) put one on us
            for (auto const& kv : bot->GetAppliedAuras())
            {
                Aura const* a = kv.second->GetBase();
                SpellInfo const* si = a->GetSpellInfo();
                if (kv.second->IsPositive() || !(si->HasAura(SPELL_AURA_PERIODIC_DAMAGE) || si->HasAura(SPELL_AURA_PERIODIC_LEECH)))
                    continue;
                Unit* by = a->GetCaster();
                if (!by || !bot->IsHostileTo(by))
                    continue;
                if (si->Dispel == DISPEL_MAGIC && sSpellMgr->GetFirstSpellInChain(si->Id) != 30108)
                {
                    ++magicDots;
                    if (by->GetTypeId() == TYPEID_PLAYER && (by->getClass() == CLASS_PRIEST || by->getClass() == CLASS_WARLOCK))
                        dotClass = true;
                }
                else if (si->Dispel == DISPEL_DISEASE)
                    disease = true;
            }
            uint32 needDots = Hp(bot) < Pm(c, PRM_DISC_DISPEL_DOTS_HP) ? 1u : (HealerDuel(c) ? 99u : 2u);
            // rogue-priest fix: one small DoT (a mage's Frostfire Bolt) is not worth a GCD + 14% base mana unless we are low
            if (needDots == 1u && !dotClass && Hp(bot) >= Pm(c, PRM_DISC_DISPEL_LONEDOT_HP))
                needDots = 2u;
            if (magicDots >= needDots && !DiscUaBlocksDispel(c, bot) && Cast(c, bot, P_DISPEL, "dispel dots self"))
                return true;
            if (disease && !bot->HasAura(552) && Hp(bot) < Pm(c, PRM_DISC_DISEASE_HP) && Cast(c, bot, 552, "abolish disease self"))
                return true;
        }
        // (v136: vs a Spellsteal mage shield below 85%, not 70% - the old Disc shields 8x per round vs Frost mage and won 6-10
        // on v135, the brain 3.1 shields and 6.7 interruptible Flash Heals per round, 2-14)
        if (lh < (stealer ? 85.0f : ((TeamBits(c) & 128u) && !c.world ? 88.0f : 95.0f)) && (lowAttacked || lh < (stealer ? 85.0f : 80.0f)) && !low->HasAura(P_WEAKSOUL) && Cast(c, low, P_SHIELD, "pw:shield"))
            return true;
        // trained by melee: keep instant heals rolling on ourselves (no cast can land here)
        if (onMe && Hp(bot) < Pm(c, PRM_DISC_RENEW_SELF_HP) && !bot->HasAura(Rank(c, P_RENEW), bot->GetGUID()) && Cast(c, bot, P_RENEW, "renew self"))
            return true;
        // Fake cast: the melee on us holds a ready interrupt. Bait it with a shadow cast (Mind Blast on it): a kick
        // locks only Shadow, and Penance / Flash Heal are safe until the interrupt is back.
        // Any interrupter in reach (warrior on us, DK with Mind Freeze at range) is baited the same way.
        // disc.mana_eco bit 8 (Disc R2): no bait below disc.eco_filler_mana. R1 replays: 3.2 baits per match vs Arms, 91%
        // ran to the end (the warrior kicked 8%), 1.9 vs rogue (24% kicked) - a full-price Mind Blast (~4% of the bar)
        // and a GCD while an ally sits below 85%
        bool noBait = (uint32(Pm(c, PRM_DISC_MANA_ECO)) & 8u) &&
                      bot->GetPower(POWER_MANA) * 100.0f < bot->GetMaxPower(POWER_MANA) * Pm(c, PRM_DISC_ECO_FILLER_MANA);
        // (disc.trained bit 16, TEAM3V3_PURE_BLUE_R1: not while a melee trains us - owner 3v3 125445: a full 1.5 s Mind Blast at
        // 41% with the warrior, the DK and its ghoul on Pure, 3 s before her death; the DK never kicked it. disc.press bit 1:
        // not while a teammate is under pressure)
        bool const baitBlocked = (DiscTrainedBit(c, 16u) && DiscTrainedBy(c)) || DiscPressHold(c);
        if (lh < 85.0f && !noBait && !baitBlocked && c.now - s.lastBaitMs > 4000)
            if (Player* thr = InterruptThreat(c, 1600))
                if (std::find(c.enemies.begin(), c.enemies.end(), thr) != c.enemies.end() && !InBreakableCc(thr) &&
                    !SpellImmune(c, thr) &&
                    Cast(c, thr, P_MINDBLAST, "bait mind blast (fake cast)"))
                {
                    s.lastBaitMs = c.now;
                    return true;
                }
        return false;
    }

    // v114b: kill pressure on one enemy - SW:Death on a low target, Devouring Plague / SW:Pain (not into our own fear:
    // only while Scream is more than 4 s away in a 1v1, 8 s otherwise), Mind Blast, offensive Penance. trained = a melee
    // is on us (instants and short casts only, checked against its interrupt).
    bool DiscOffense(Ctx& c, Player* t, bool trained)
    {
        Player* bot = c.bot;
        if (SpellImmune(c, t))
            return false;
        if (c.co->ccPending == t->GetGUID() && c.now - c.co->ccPendingMs < 1500)
            return false;
        uint32 scream = Rank(c, P_SCREAM);
        uint32 screamLeft = OnCd(bot, scream) ? bot->GetSpellCooldownDelay(scream) : 0;
        bool dotOk = (!IsMeleeP(t) || screamLeft > (c.enemies.size() == 1 ? 4000u : 8000u)) && DotNotWar(c, t);
        bool const hold = DiscFloorHold(c, t);  // disc.mana_floor
        if (Hp(t) < Pm(c, PRM_DISC_SWD_TGT_HP) && Hp(bot) > 50.0f && Cast(c, t, P_SWD, "sw:death (execute)"))
            return true;
        if (dotOk && !hold && !t->HasAura(Rank(c, P_DEVOUR), bot->GetGUID()) && Cast(c, t, P_DEVOUR, "devouring plague"))
        {
            c.s->lastDotMs = c.now;
            return true;
        }
        if (dotOk && !t->HasAura(Rank(c, P_SWP), bot->GetGUID()) && Cast(c, t, P_SWP, "sw:pain (offense)"))
        {
            c.s->lastDotMs = c.now;
            return true;
        }
        // v117: healthy and not trained: Mind Blast also into a ready interrupt (a Counterspell on it locks only Shadow;
        // Penance / Holy Fire / Smite stay castable) - waiting for the interrupt to go on cooldown meant no damage at all
        bool baitOk = !trained && Hp(bot) > Pm(c, PRM_DISC_BAIT_HP);
        if (!hold && (CastSafe(c, 1600) || baitOk) && Cast(c, t, P_MINDBLAST, trained ? "mind blast (trained offense)" : "mind blast (offense)"))
            return true;
        if (!hold && CastSafe(c, 2000) && Hp(t) < 50.0f && Cast(c, t, P_PENANCE, "penance (offense)"))
            return true;
        // v116: Mana Burn a mana user with a full bar in a 1v1 (a Frost mage out of mana stops at Frostbolt)
        float myMana = 100.0f * bot->GetPower(POWER_MANA) / std::max<uint32>(1, bot->GetMaxPower(POWER_MANA));
        // v122: not into a Shadow priest (Vampiric Touch / Dispersion refill it; Disc vs Shadow: 4.7 Mana Burns per round,
        // our mana gone at 90 s, the Shadow's at 25-50%)
        if (!DiscBurnFloorOk(c))
            return false;
        if (!trained && c.enemies.size() == 1 && !t->HasSpell(15473) && t->GetMaxPower(POWER_MANA) && t->GetPower(POWER_MANA) * 100 / t->GetMaxPower(POWER_MANA) > 35 &&
            // v126: and only while we are not far behind on mana (vs Holy paladin: 10 burns per round left us at 0% at 150 s, the paladin at 11% and regenerating)
            myMana > Pm(c, PRM_DISC_BURN_MIN_MANA) && myMana >= 100.0f * t->GetPower(POWER_MANA) / t->GetMaxPower(POWER_MANA) - 10.0f && CastSafe(c, 3000) && Cast(c, t, P_MANABURN, "mana burn"))
            return true;
        return false;
    }

    // Disc R1 (disc.kill_assist, owner: "priest sometimes could help with damage"): the kill target is about to die and
    // the team is safe - a few offensive GCDs AHEAD of the top-up heals (before, damage came only after every heal, PoM
    // and Renew: with the partner at 68% the priest Flash Healed while the target sat at 20%). Window: a teammate is on
    // the target, target below disc.assist_tgt_hp with the team >= 75%, or below 25% with the team >= assist_safe_hp;
    // no enemy burst cooldown running on one of ours (unless the team is >= 80%). SW:Death, Mind Blast, Holy Fire;
    // Penance only with the team >= 80% (it is the heal cooldown); Smite last. Trained by a melee: SW:Death only.
    bool DiscKillAssist(Ctx& c, Player* low, Player* onMe, bool wantStill)
    {
        if (Pm(c, PRM_DISC_KILL_ASSIST) < 0.5f || c.allies.size() < 2 || DiscPressHold(c))
            return false;
        Player* bot = c.bot;
        Player* t = DamageTarget(c);
        if (!t || InBreakableCc(t) || SpellImmune(c, t) || Hp(t) >= Pm(c, PRM_DISC_ASSIST_TGT_HP) || Dist(bot, t) > 36.0f || !Los(bot, t))
            return false;
        if (c.co->ccPending == t->GetGUID() && c.now - c.co->ccPendingMs < 1500)
            return false;
        float lh = Hp(low);
        if (lh < (Hp(t) < 25.0f ? Pm(c, PRM_DISC_ASSIST_SAFE_HP) : std::max(75.0f, Pm(c, PRM_DISC_ASSIST_SAFE_HP))))
            return false;
        if (100.0f * bot->GetPower(POWER_MANA) / std::max<uint32>(1, bot->GetMaxPower(POWER_MANA)) < 10.0f)
            return false;
        bool pressed = false;
        for (Player* a : c.allies)
            if (a != bot && (a->GetVictim() == t || a->GetTarget() == t->GetGUID()))
                pressed = true;
        if (!pressed)
            return false;
        if (lh < 80.0f)
            for (Player* e : c.enemies)
                if (!Controlled(e) && e->GetVictim() && GuardBurst(e))
                    return false;
        if (Hp(bot) > 60.0f && Cast(c, t, P_SWD, "assist: sw:death"))
            return true;
        if (onMe)
            return false;
        if (CastSafe(c, 1600) && Cast(c, t, P_MINDBLAST, "assist: mind blast"))
            return true;
        if (wantStill && CastSafe(c, 2100) && Cast(c, t, P_HOLYFIRE, "assist: holy fire"))
            return true;
        if (lh >= 80.0f && CastSafe(c, 2000) && Cast(c, t, P_PENANCE, "assist: penance"))
            return true;
        if (wantStill && lh >= 80.0f && CastSafe(c, 2600) && Cast(c, t, P_SMITE, "assist: smite"))
            return true;
        return false;
    }

    // disc.oom_duel: the trickle of mana in the endgame (replay parena_20261124_205727, 1v1 Disc vs Disc from 142 to
    // 329 s,
    // both at 0-8%: the enemy shielded itself 6x, kept SW:Pain on us, Penance + SW:Death + Devouring Plague, 100% HP
    // all
    // along; we spent it on 6 Prayer of Mending + 4 Flash Heal at full HP, never shielded and wanded 72 times).
    // Order: below disc.oom_heal_hp heal (Penance, then Flash Heal); PW:S on ourselves; SW:Pain on the enemy;
    // SW:Death on a
    // low enemy; Penance on the enemy (our HP above the heal line); the wand fills the rest (RoleHealer). No Prayer of
    // Mending / Renew / Flash Heal above the heal line.
    bool DiscOomStep(Ctx& c, Player* low)
    {
        Player* bot = c.bot;
        float const healHp = Pm(c, PRM_DISC_OOM_HEAL_HP);
        Player* hurt = (low && Hp(low) < healHp) ? low : (Hp(bot) < healHp ? bot : nullptr);
        if (hurt)
        {
            if (CastSafe(c, 2000) && Cast(c, hurt, P_PENANCE, "oom duel: penance (heal)"))
                return true;
            if (CastSafe(c, 1600) && Cast(c, hurt, P_FLASH, "oom duel: flash heal"))
                return true;
        }
        if (!bot->HasAura(P_WEAKSOUL) && !bot->HasAura(Rank(c, P_SHIELD)) &&
            Cast(c, bot, P_SHIELD, "oom duel: pw:shield self"))
            return true;
        Player* t = DamageTarget(c);
        if (!t || InBreakableCc(t) || SpellImmune(c, t) || Dist(bot, t) > 30.0f || !Los(bot, t))
            return false;
        if (!t->HasAura(Rank(c, P_SWP), bot->GetGUID()) && DotNotWar(c, t) && Cast(c, t, P_SWP, "oom duel: sw:pain"))
        {
            c.s->lastDotMs = c.now;
            return true;
        }
        if (Hp(t) < Pm(c, PRM_DISC_SWD_TGT_HP) && Hp(bot) > healHp && Cast(c, t, P_SWD, "oom duel: sw:death"))
            return true;
        if (Hp(bot) > healHp && CastSafe(c, 2000) && Cast(c, t, P_PENANCE, "oom duel: penance (enemy)"))
            return true;
        return false;
    }

    bool DiscHeal(Ctx& c, Player* low, Player* onMe, Player* partner, bool wantStill)
    {
        Player* bot = c.bot;
        float lh = Hp(low);
        bool lowAttacked = MeleeOn(c, low, 6.0f) != nullptr;
        if (DiscOomDuel(c))  // disc.oom_duel
            return DiscRegen(c) || DiscOomStep(c, low);
        if (DiscKillAssist(c, low, onMe, wantStill))
            return true;
        if (DiscRegen(c))
            return true;
        // Disc R1 (disc.mana_eco bit 2): Shadowfiend as soon as mana is below disc.fiend_mana and nobody is in danger -
        // before, it sat in Utility behind every heal, PoM and Renew and came out late or never in a pressured game
        if ((uint32(Pm(c, PRM_DISC_MANA_ECO)) & 2u) && lh >= 50.0f && c.allies.size() > 1 &&
            100.0f * bot->GetPower(POWER_MANA) / std::max<uint32>(1, bot->GetMaxPower(POWER_MANA)) < Pm(c, PRM_DISC_FIEND_MANA))
        {
            Player* ft = DamageTarget(c);
            if (ft && !InBreakableCc(ft) && !SpellImmune(c, ft) && DiscPressFiendOk(c) && Cast(c, ft, P_FIEND, "eco: shadowfiend"))
                return true;
        }
        // v130: 1v1 vs a healer: no top-ups - every heal is mana the race needs for damage (Disc mirror v129/v130: the
        // brain healed 48k and dealt 24k per round, the old priest healed 18k and dealt 70k; 0-16)
        bool hd = HealerDuel(c);
        // TB_EFFHEAL (128): arena team fights - no top-ups on a healthy ally, no PoM on a full-HP team (mana policy: both
        // priests of a 2v2 mirror are at 0% by 60-80 s)
        bool eff = !c.world && (TeamBits(c) & 128u);
        if (lh < Pm(c, PRM_DISC_PENANCE_HP) && CastSafe(c, 2000) && Cast(c, low, P_PENANCE, "penance"))
            return true;
        // v114: Penance also through a ready interrupt below 60% (its first bolt heals on cast; a melee with Pummel always
        // ready next to us meant no Penance at all in a 1v1)
        if (lh < Pm(c, PRM_DISC_PENANCE_KICK_HP) && Cast(c, low, P_PENANCE, "penance (through interrupt)"))
            return true;
        // Prayer of Mending on the attacked ally
        bool pomUp = false;
        for (Player* a : c.allies)
            if (a->HasAura(P_POM_BUFF))
                pomUp = true;
        bool stealer = SpellStealer(c);
        // disc.mana_eco bit 4 (Disc R2, heal order). Before: Penance only below 50% (60% through a kick), Flash Heal from
        // 70%, then Prayer of Mending / Renew, and the "top-up" Penance (below 70%) sat behind the Flash Heal that had
        // already fired. R1 replays per match: Flash Heal 9.3 / 5.9 / 8.8 (Arms / rogue / Unholy mirror) = 46 / 29 / 44% of
        // a mana bar, the largest item; Penance 5.6 / 3.2 / 2.0 with a 10 s cooldown (10 / 13 / 17 possible). Penance heals
        // about twice a Flash Heal for less mana. Now: Penance as soon as any heal is due; above 50% the instants
        // (Prayer of Mending, Renew) before a Flash Heal.
        if ((uint32(Pm(c, PRM_DISC_MANA_ECO)) & 4u) && !hd && lh < Pm(c, PRM_DISC_FLASH_HP))
        {
            if (CastSafe(c, 2000) && Cast(c, low, P_PENANCE, "eco: penance (before flash)"))
                return true;
            if (lh >= 50.0f)
            {
                if (!pomUp && !stealer && Cast(c, lowAttacked ? low : (partner ? partner : bot), P_POM, "eco: prayer of mending (before flash)"))
                    return true;
                if (!low->HasAura(Rank(c, P_RENEW), bot->GetGUID()) && Cast(c, low, P_RENEW, "eco: renew (before flash)"))
                    return true;
            }
        }
        if (lh < (hd ? Pm(c, PRM_DISC_FLASH_HP_HD) : Pm(c, PRM_DISC_FLASH_HP)) && CastSafe(c, 1600) && (wantStill || lh < 45.0f) && Cast(c, low, P_FLASH, "flash heal"))
            return true;
        if (!pomUp && (!stealer || lh < 75.0f) && !(HealerDuel(c) && lh >= 90.0f) && !(eff && lh >= 95.0f && !lowAttacked) && Cast(c, lowAttacked ? low : (partner ? partner : bot), P_POM, "prayer of mending"))
            return true;
        if (lh < (stealer ? 70.0f : (hd ? 65.0f : (eff ? 75.0f : 90.0f))) && !low->HasAura(Rank(c, P_RENEW), bot->GetGUID()) && Cast(c, low, P_RENEW, "renew"))
            return true;
        if (lh < (hd ? 55.0f : (eff ? 70.0f : Pm(c, PRM_DISC_TOPUP_PENANCE_HP))) && CastSafe(c, 2000) && Cast(c, low, P_PENANCE, "penance top-up"))
            return true;
        if (!hd && !eff && lh < Pm(c, PRM_DISC_TOPUP_FLASH_HP) && CastSafe(c, 1600) && wantStill && Cast(c, low, P_FLASH, "flash heal top-up"))
            return true;
        // v114b: trained but healthy: offense on the melee (matrix: Disc vs Sub rogue, 6 of 16 rounds over 120 s - the
        // priest sat at full HP topping itself up while the rogue never dropped below 55%)
        // (disc.trained bit 1: not in a team fight - every GCD there goes to staying alive)
        bool const trainedHold = DiscTrainedHold(c);
        bool const pressHold = DiscPressHold(c);  // disc.press bit 1
        if (!trainedHold && !pressHold && onMe && Hp(bot) >= Pm(c, PRM_DISC_OFFENSE_SAFE_HP) && lh >= Pm(c, PRM_DISC_OFFENSE_SAFE_HP) && !InBreakableCc(onMe) && !SpellImmune(c, onMe) && DiscOffense(c, onMe, true))
            return true;
        // disc.trained bit 1: instants on ourselves first (a cast is a kick target under the melee)
        if (trainedHold)
        {
            if (Hp(bot) < 97.0f && !bot->HasAura(Rank(c, P_RENEW), bot->GetGUID()) && Cast(c, bot, P_RENEW, "trained: renew self"))
                return true;
            if (!pomUp && !stealer && Cast(c, bot, P_POM, "trained: prayer of mending self"))
                return true;
        }
        // trained and nothing else to press: no empty GCD - top ourselves up, else hit the melee with Mind Blast
        if (onMe && CastSafe(c, 2000))
        {
            if (Hp(bot) < 98.0f && Cast(c, bot, P_PENANCE, "penance self (trained)"))
                return true;
            if (Hp(bot) < 92.0f && Cast(c, bot, P_FLASH, "flash heal self (trained)"))
                return true;
            // (owner loss 2026-11-27 134803: Mind Blast at 33-36% under a DK + warrior train - the filler waits for a healthy priest)
            if (!trainedHold && !pressHold && Hp(bot) >= 70.0f && !InBreakableCc(onMe) && !SpellImmune(c, onMe) && Cast(c, onMe, P_MINDBLAST, "mind blast (trained filler)"))
                return true;
        }
        return false;
    }

    bool DiscUtility(Ctx& c, Player* low, Player* partner, Player* dt)
    {
        Player* bot = c.bot;
        float lh = Hp(low);
        float mana = 100.0f * bot->GetPower(POWER_MANA) / std::max<uint32>(1, bot->GetMaxPower(POWER_MANA));
        if (DiscOomDuel(c))  // disc.oom_duel: only the Shadowfiend (it returns mana)
            return mana < Pm(c, PRM_DISC_FIEND_MANA) && dt && !SpellImmune(c, dt) &&
                   Cast(c, dt, P_FIEND, "oom duel: shadowfiend");
        bool const trainedHold = DiscTrainedHold(c) || DiscPressHold(c);  // disc.trained bit 1 / disc.press bit 1: no offensive dispel
        // disc.press bit 1: the free GCD goes to the pressed teammate - PW:Shield, else Renew (most enemies on it first)
        if (DiscPressHold(c))
        {
            Player* best = nullptr;
            int bestN = 0;
            for (Player* a : c.allies)
            {
                if (a != bot && (Dist(bot, a) >= 40.0f || !Los(bot, a)))
                    continue;
                int const n = PressCount(c, a);
                if (n > bestN || (n == bestN && n && best && Hp(a) < Hp(best)))
                {
                    best = a;
                    bestN = n;
                }
            }
            if (best && !best->HasAura(P_WEAKSOUL) && !best->HasAura(Rank(c, P_SHIELD)) &&
                !(SpellStealer(c) && Hp(best) > 90.0f) && Cast(c, best, P_SHIELD, "press: pw:shield (pressed ally)"))
                return true;
            if (best && Hp(best) < 97.0f && !best->HasAura(Rank(c, P_RENEW), bot->GetGUID()) &&
                Cast(c, best, P_RENEW, "press: renew (pressed ally)"))
                return true;
        }
        for (Player* e : c.enemies)
            if (!trainedHold && EnemyDispelWorth(e) && Dist(bot, e) < 30.0f && Cast(c, e, P_DISPEL, "dispel enemy buff"))
                return true;
        // disc.team_dispel: heal buffs off the kill target while a teammate is on it (team above 60%, mana above the floor)
        if (!trainedHold && Pm(c, PRM_DISC_TEAM_DISPEL) > 0.5f && !c.world && !bot->duel && c.allies.size() > 1 && dt && !IsHealerP(dt) && lh >= 60.0f &&
            mana > Pm(c, PRM_DISC_TEAM_DISPEL_MANA) && c.now - c.s->lastTeamDispelMs > uint32(Pm(c, PRM_DISC_TEAM_DISPEL_GAP_MS)) &&
            !InBreakableCc(dt) && !SpellImmune(c, dt) && Dist(bot, dt) < 30.0f && Los(bot, dt))
        {
            bool mateOn = false;
            for (Player* a : c.allies)
                if (a != bot && !IsHealerP(a) && (a->GetVictim() == dt || a->GetTarget() == dt->GetGUID()) && Dist(a, dt) < 36.0f)
                    mateOn = true;
            if (mateOn && TeamDispelWorth(dt) && Cast(c, dt, P_DISPEL, "team dispel (kill target heal buffs)"))
            {
                c.s->lastTeamDispelMs = c.now;
                return true;
            }
        }
        if (Rank(c, P_INNERFIRE) && !bot->HasAura(Rank(c, P_INNERFIRE)) && lh > 70.0f && !SpellStealer(c) && Cast(c, bot, P_INNERFIRE, "inner fire"))
            return true;
        if (mana < Pm(c, PRM_DISC_FIEND_MANA) && dt && DiscPressFiendOk(c) && Cast(c, dt, P_FIEND, "shadowfiend"))
            return true;
        if (lh > 92.0f && partner && !partner->HasAura(P_WEAKSOUL) && MeleeOn(c, partner, 8.0f) && Cast(c, partner, P_SHIELD, "pw:shield partner"))
            return true;
        // v142: pre-shield the partner an enemy is targeting (a caster too, not only a melee in contact) while mana allows
        if (partner && partner != bot && mana > 50.0f && !partner->HasAura(P_WEAKSOUL) && !partner->HasAura(Rank(c, P_SHIELD)))
            for (Player* e : c.enemies)
                if (e->GetVictim() == partner && Dist(e, partner) < 40.0f && Los(e, partner) &&
                    Cast(c, partner, P_SHIELD, "pw:shield partner (pre-shield)"))
                    return true;
        return false;
    }

    // SW:P on the enemies (on a melee only when our Scream is far from ready or it is the last enemy - a DoT breaks
    // the fear), Mind Blast and Smite on the kill target.
    bool DiscDamage(Ctx& c, Player* dt, float lh, bool wantStill)
    {
        Player* bot = c.bot;
        if (DiscOomDuel(c))  // disc.oom_duel: DiscHeal / DiscOomStep spend the trickle, the wand fills in
            return false;
        if (DiscTrainedHold(c))  // disc.trained bit 1
            return false;
        if (DiscPressHold(c))  // disc.press bit 1: a teammate is under pressure - heals only
            return false;
        bool const floorHold = DiscFloorHold(c, dt);  // disc.mana_floor
        bool lastOne = c.enemies.size() == 1 && !(Pm(c, PRM_HEALER_DUEL_FIX) > 0.5f && EnemyUnseen(c));
        bool screamFar = OnCd(bot, Rank(c, P_SCREAM)) && bot->GetSpellCooldownDelay(Rank(c, P_SCREAM)) > 8000;
        uint32 swp = Rank(c, P_SWP);
        // Disc R1 (disc.mana_eco bit 1): team fight with an enemy DPS alive - below disc.eco_filler_mana no filler damage
        // (Smite / Holy Fire / Mind Blast, DoTs on non-kill targets, Devouring Plague): arena R1 measured 4-6 Smite, 3 Holy
        // Fire, 4-6 Mind Blast per match (~a third of the mana bar) on the side that was dry at 60 s. Kept: SW:Pain on the
        // kill target, everything on a target below 50%, the wand. (TB_MANA gated only the last three and only below 60%.)
        bool poor = (uint32(Pm(c, PRM_DISC_MANA_ECO)) & 1u) && !lastOne && c.allies.size() > 1 &&
                    100.0f * bot->GetPower(POWER_MANA) / std::max<uint32>(1, bot->GetMaxPower(POWER_MANA)) < Pm(c, PRM_DISC_ECO_FILLER_MANA);
        for (Player* e : c.enemies)
        {
            if (InBreakableCc(e) || SpellImmune(c, e) || e->HasAura(swp, bot->GetGUID()))
                continue;
            if (poor && e != dt)
                continue;
            if (floorHold && e != dt)
                continue;
            // team.no_offdot (arena R1c): a teammate with a breakable CC (mage, rogue, hunter, warlock, Ret, shaman, druid)
            // needs the off-targets clean - Polymorph is not cast on a target with a DoT (rogue + mage + Disc mirror
            // 2026-11-21: SW:Pain on the enemy healer 1.5 and on both enemy DPS 5.9 per match, Polymorph on the healer 0.1;
            // with mage.team_cc=1 2.4)
            if (e != dt && Pm(c, PRM_TEAM_NO_OFFDOT) > 0.5f && !bot->duel && !lastOne)
            {
                bool ccMate = false;
                for (Player* a : c.allies)
                    if (a != bot && !IsHealerP(a))
                        switch (a->getClass())
                        {
                            case CLASS_MAGE: case CLASS_ROGUE: case CLASS_HUNTER: case CLASS_WARLOCK: case CLASS_PALADIN:
                            case CLASS_SHAMAN: case CLASS_DRUID:
                                ccMate = true;
                                break;
                            default:
                                break;
                        }
                if (ccMate)
                    continue;
            }
            if (c.co->ccPending == e->GetGUID() && c.now - c.co->ccPendingMs < 1500)
                continue;
            // v114: never a DoT on a melee while our Scream is close to ready, the last enemy too (a DoT breaks the fear, and
            // in a 1v1 the fear is our free-cast window: SW:P on the warrior blocked half of our Screams)
            if (IsMeleeP(e) && !screamFar)
                continue;
            if (!DotNotWar(c, e))
                continue;
            if (Dist(bot, e) < 30.0f && Cast(c, e, P_SWP, lastOne ? "sw:pain (last enemy)" : "sw:pain"))
            {
                c.s->lastDotMs = c.now;
                return true;
            }
        }
        // disc.mana_eco bit 32 (Disc R2): team fight, the kill target is not low - Mana Burn the enemy healer ahead of the
        // Mind Blast / Holy Fire / Smite filler (before: only in a 1v1). One burn takes 10% of its bar for ~3.5% of ours;
        // R1: the enemy priest is dry at ~80 s on its own, and the filler (Smite 0.9-5.5, Holy Fire 1.1-3.5, Mind Blast
        // 5-5.8 per match = 30-54% of our bar) bought 22-41k damage a healer tops up. A kick on it locks Shadow only.
        if ((uint32(Pm(c, PRM_DISC_MANA_ECO)) & 32u) && !lastOne && c.allies.size() > 1 && wantStill && lh >= 75.0f &&
            !(dt && Hp(dt) < 50.0f) && (Pm(c, PRM_DISC_BURN_STEP) > 0.5f || CastSafe(c, 3000)) && DiscBurnFloorOk(c))  // (burn_step: a kick on it locks Shadow only - no hold)
            for (Player* e : c.enemies)
            {
                if (!IsHealerP(e) || InBreakableCc(e) || SpellImmune(c, e) || !e->GetMaxPower(POWER_MANA) || e->getPowerType() != POWER_MANA)
                    continue;
                if (e->GetPower(POWER_MANA) * 100 < e->GetMaxPower(POWER_MANA) * 12)
                    continue;
                if (c.co->ccPending == e->GetGUID() && c.now - c.co->ccPendingMs < 1500)
                    continue;
                if (Cast(c, e, P_MANABURN, "eco: mana burn (enemy healer)"))
                    return true;
            }
        if (dt && !InBreakableCc(dt))
        {
            // v114b: execute / DoT / Mind Blast / offensive Penance first, then Holy Fire and Smite while standing
            if (!SpellImmune(c, dt) && (!poor || Hp(dt) < 50.0f) && DiscOffense(c, dt, false))
                return true;
            if (poor)
                return false;
            if (floorHold)
                return false;
            // (v129: vs a healer down to 55% - the old priest smited at any HP and won the mirror on damage)
            if (lh >= ((HealerDuel(c) || lastOne) ? 55.0f : 75.0f) && wantStill && CastSafe(c, 2600) && Cast(c, dt, P_HOLYFIRE, lastOne ? "holy fire (last enemy)" : "holy fire (team safe)"))
                return true;
            if (CastSafe(c, 1600) && Cast(c, dt, P_MINDBLAST, lastOne ? "mind blast (last enemy)" : "mind blast (team safe)"))
                return true;
            if (lh >= ((HealerDuel(c) || lastOne) ? 55.0f : 75.0f) && wantStill && CastSafe(c, 2600) && Cast(c, dt, P_SMITE, lastOne ? "smite (last enemy)" : "smite (team safe)"))
                return true;
        }
        return false;
    }

    HealerSpec const SPEC_PRIEST_DISC = {&KIT_DISC, SPELL_SCHOOL_MASK_SHADOW, &DiscEmergency, &DiscHeal, &DiscUtility,
                                         &DiscDamage};
}  // namespace BrainImpl
