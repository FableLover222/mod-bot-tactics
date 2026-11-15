/*
 * mod-bot-tactics - PvP brain: per-class ability tables (data, not behaviour). The role layers (RoleRanged.h,
 * RoleHealer.h, RoleMelee.h) read a spec's Kit by meaning ("my interrupt", "my slow", "my healer CC") so a new
 * class mostly needs a new table plus its rotation. All ids are rank 1; the bot's highest known rank is resolved
 * per bot (Rank()). 0 = the class has nothing for that slot.
 */

namespace BrainImpl
{
    enum : uint32
    {
        // warrior
        W_MORTAL = 12294, W_OVERPOWER = 7384, W_REND = 772, W_HAMSTRING = 1715, W_CHARGE = 100, W_INTERCEPT = 20252,
        W_PUMMEL = 6552, W_INTIMIDATE = 5246, W_HOWL = 12323, W_HEROIC = 78, W_EXECUTE = 5308, W_SLAM = 1464,
        W_BLADESTORM = 46924, W_SWEEPING = 12328, W_DISARM = 676, W_SHATTER = 64382, W_BERSERKER = 18499,
        W_ENRAGED_REGEN = 55694, W_BATTLE = 2457, W_ZERKER = 2458, W_DEFSTANCE = 71, W_BLOODRAGE = 2687,
        W_RECKLESS = 1719, W_RETALIATION = 20230, W_VICTORY = 34428, W_INTERVENE = 3411, W_HEROIC_THROW = 57755,
        W_BATTLESHOUT = 6673, W_THUNDERCLAP = 6343, W_DEMOSHOUT = 1160,
        // death knight
        D_ICY = 45477, D_PLAGUE = 45462, D_SCOURGE = 55090, D_COIL = 47541, D_BLOODSTRIKE = 45902, D_BOIL = 48721,
        D_CHAINS = 45524, D_GRIP = 49576, D_FREEZE = 47528, D_STRANGULATE = 47476, D_AMS = 48707, D_IBF = 48792,
        D_LICHBORNE = 49039, D_GARGOYLE = 49206, D_BONESHIELD = 49222, D_RAISEDEAD = 46584, D_DEATHPACT = 48743,
        D_HORN = 57330, D_ERW = 47568, D_DND = 43265, D_DEATHSTRIKE = 49998, D_OBLITERATE = 49020,
        D_FROSTSTRIKE = 49143, D_HOWLING = 49184, D_HUNGERING = 49203, D_PESTILENCE = 50842, D_UNHOLY_PRES = 48265,
        D_GNAW = 47481, D_FROST_FEVER = 55095, D_BLOOD_PLAGUE = 55078, D_BLOODTAP = 45529,
        // paladin
        R_CRUSADER = 35395, R_STORM = 53385, R_JUSTICE_J = 53407, R_LIGHT_J = 20271, R_EXORCISM = 879,
        R_WRATH = 24275, R_CONSECRATE = 26573, R_HOJ = 853, R_REPENT = 20066, R_AVENGING = 31884, R_BUBBLE = 642,
        R_DIVPROT = 498, R_HOF = 1044, R_HOP = 1022, R_SACRIFICE = 6940, R_LOH = 633, R_FLASH = 19750,
        R_CLEANSE = 4987, R_COMMAND = 20375, R_RIGHTEOUS = 21084, R_VENGEANCE = 31801, R_CORRUPTION = 53736,
        R_PLEA = 54428, R_SACRED = 53601, R_ARTOFWAR = 59578, R_ARTOFWAR1 = 53489, R_FORBEARANCE = 25771,
        // racials
        ARCANE_TORRENT_MANA = 28730, ARCANE_TORRENT_RP = 50613, ARCANE_TORRENT_EN = 25046, STONEFORM = 20594,
        WAR_STOMP = 20549
    };

    // Ability table of a spec. Slots are read by the role layers; order inside an array = preference.
    struct Kit
    {
        // control
        uint32 interrupt[3] = {};   // spell interrupts / silences (melee: Pummel, Mind Freeze, Strangulate ...)
        uint32 ccHealer[3] = {};    // CC we put on the enemy healer in the kill window (breakable ones first)
        uint32 ccShort = 0;         // short CC usable as a peel (Scatter Shot, Intimidating Shout, Hammer of Justice)
        uint32 ccLongGround = 0;    // ground-targeted long CC (Freezing Arrow)
        uint32 stun = 0;            // kill-window stun
        // movement
        uint32 slowRanged = 0;      // ranged snare (Concussive Shot, Chains of Ice)
        uint32 slowMelee = 0;       // melee-range snare (Wing Clip, Hamstring)
        uint32 slowAoe = 0;         // AoE snare around us (Frost Trap, Piercing Howl)
        uint32 gapCloser[3] = {};   // run-in tools (Charge, Intercept)
        uint32 gapPull = 0;         // pull the enemy to us (Death Grip)
        uint32 escape = 0;          // jump away (Disengage)
        uint32 freedomSelf = 0;     // remove our own roots / snares (Master's Call, Hand of Freedom)
        uint32 freedomAlly = 0;     // the same on a teammate
        // survival
        uint32 immune = 0;          // full / deflect immunity (Deterrence, Divine Shield)
        uint32 defMajor = 0;        // big damage reduction (Icebound Fortitude, Divine Protection)
        uint32 defMinor = 0;        // self heal / small reduction (Enraged Regeneration)
        uint32 antiMagic = 0;       // vs casters (Anti-Magic Shell)
        uint32 antiFear = 0;        // pre-empt fear (Berserker Rage, Lichborne)
        uint32 allyProtect = 0;     // physical immunity on a teammate (Hand of Protection)
        uint32 allySave = 0;        // emergency save on a teammate (Lay on Hands, Pain Suppression)
        // offense / tricks
        uint32 burst[3] = {};       // cooldowns for the kill window
        uint32 immunityBreak = 0;   // removes Divine Shield / Ice Block (Shattering Throw, Mass Dispel)
        uint32 disarm = 0;          // vs a bursting melee
        uint32 reset = 0;           // cooldown reset (Readiness)
        uint32 meleeStrike = 0;     // melee filler of a ranged class (Raptor Strike)
    };

    // Enemy gap closers the ranged layer pre-empts (deflect / immunity before they land).
    struct GapCloserInfo
    {
        uint32 spell;
        uint8 cls;
        float minR, maxR;
    };
    GapCloserInfo const ENEMY_GAPCLOSERS[] = {
        {W_INTERCEPT, CLASS_WARRIOR, 8.0f, 25.0f},
        {D_GRIP, CLASS_DEATH_KNIGHT, 5.0f, 30.0f},
    };

    // Battle Shout does not stack with (Greater) Blessing of Might: with a paladin's blessing on us the shout still
    // "succeeds" but no aura lands, so a "shout missing" check recast it every GCD (Arms + Holy paladin 2v2 mirror:
    // 180 shouts per match, the rage gone, 16 of 16 matches timed out at 28k damage per side).
    bool HasMightBlessing(Unit* u)
    {
        for (auto const& kv : u->GetAppliedAuras())
        {
            uint32 first = sSpellMgr->GetFirstSpellInChain(kv.first);
            if (first == 19740 || first == 25782)
                return true;
        }
        return false;
    }

    Kit MakeHunterKit()
    {
        Kit k;
        k.interrupt[0] = H_SILENCE;
        k.ccShort = H_SCATTER;
        k.ccLongGround = H_FREEZEARROW;
        k.slowRanged = H_CONC;
        k.slowMelee = H_WINGCLIP;
        k.slowAoe = H_FROSTTRAP;
        k.escape = H_DISENGAGE;
        k.freedomSelf = H_MASTERSCALL;
        k.freedomAlly = H_MASTERSCALL;
        k.immune = H_DETER;
        k.burst[0] = H_RAPID;
        k.reset = H_READINESS;
        k.meleeStrike = H_RAPTOR;
        return k;
    }

    Kit MakeDiscKit()
    {
        Kit k;
        k.ccShort = P_SCREAM;
        k.allySave = P_PAINSUP;
        k.immunityBreak = P_MASSDISPEL;
        return k;
    }

    Kit MakeArmsKit()
    {
        Kit k;
        k.interrupt[0] = W_PUMMEL;
        k.ccHealer[0] = W_INTIMIDATE;
        k.ccShort = W_INTIMIDATE;
        k.slowMelee = W_HAMSTRING;
        k.slowAoe = W_HOWL;
        k.gapCloser[0] = W_CHARGE;
        k.gapCloser[1] = W_INTERCEPT;
        k.defMinor = W_ENRAGED_REGEN;
        k.antiFear = W_BERSERKER;
        k.burst[0] = W_BLADESTORM;
        k.burst[1] = W_RECKLESS;
        k.immunityBreak = W_SHATTER;
        k.disarm = W_DISARM;
        return k;
    }

    Kit MakeUnholyKit()
    {
        Kit k;
        k.interrupt[0] = D_FREEZE;
        k.interrupt[1] = D_STRANGULATE;
        k.ccHealer[0] = D_STRANGULATE;
        k.slowRanged = D_CHAINS;
        k.gapPull = D_GRIP;
        k.defMajor = D_IBF;
        k.antiMagic = D_AMS;
        k.antiFear = D_LICHBORNE;
        k.burst[0] = D_GARGOYLE;
        return k;
    }

    Kit MakeRetKit()
    {
        Kit k;
        k.ccHealer[0] = R_REPENT;
        k.ccShort = R_HOJ;
        k.stun = R_HOJ;
        k.freedomSelf = R_HOF;
        k.freedomAlly = R_HOF;
        k.immune = R_BUBBLE;
        k.defMajor = R_DIVPROT;
        k.allyProtect = R_HOP;
        k.allySave = R_LOH;
        k.burst[0] = R_AVENGING;
        return k;
    }

    Kit const KIT_HUNTER = MakeHunterKit();
    Kit const KIT_DISC = MakeDiscKit();
    Kit const KIT_ARMS = MakeArmsKit();
    Kit const KIT_UNHOLY = MakeUnholyKit();
    Kit const KIT_RET = MakeRetKit();
}  // namespace BrainImpl
