/*
 * mod-bot-tactics - duel preparation ("prep") and anti-stealth for bots.
 *
 * Prep session per bot (world thread, own 250 ms tick):
 *   - every tick until the duel runs: dismount (and cancel a mount cast), leave vehicle / travel forms (travel,
 *     aqua, flight, ghost wolf), stand up (ends eating / drinking), root in place (BotTactics.Gate.Prep.Root);
 *   - one cast per tick (GCD and running casts respected) from BotTactics.Gate.Prep.<Class>, in list order,
 *     only if known / castable (PlayerbotAI::CanCastSpell + CastSpell, as Pvp/BtPvp.cpp) and not already active;
 *     "late:" entries only during the 3 s countdown (PW:Shield, Stealth, Prowl ...);
 *   - at duel start the root is lifted (PlayerScript OnPlayerDuelStart, map thread, so the duelists are free the
 *     very moment the duel starts) and, if the opponent is stealthed / invisible and not detected, the bot runs
 *     BotTactics.Gate.AntiStealth.<Class> for up to AntiStealth.Secs (until 8 s after the opponent shows up).
 *
 * Player -> bot challenge (any playerbot, not only the gate crowd; BotTactics.Gate.Prep.PlayerDuels): playerbots
 * accepts through its "duel" strategy (trigger "duel requested" on the queued SMSG_DUEL_REQUESTED, then
 * AcceptDuelAction). We cannot remove that packet without modifying mod-playerbots, so the duel request hook
 * (same map thread as the bot) freezes the bot's AI with SetNextCheckDelay; the world tick keeps it frozen while
 * the bot prepares, then accepts with CMSG_DUEL_ACCEPTED itself after AcceptDelayMin-MaxMs and lets the AI wake
 * up. The AI then handles the queued request during the countdown, where AcceptDuelAction is a no-op (state is
 * no longer "challenged", health is full). Below 90% health the bot declines as stock playerbots would (unless
 * the challenger is its master). Buffing continues during the countdown.
 *
 * Gate bot-vs-bot (Kind::Gate): GateDuels calls Begin for both bots once they stand on their duel slot and only
 * casts the request when both are done (or Prep.MaxSecs passed). The AI is frozen during that pre-request phase
 * only (no request packet is pending then), so the bots do not wander, mount or start eating.
 */

#include "DuelPrep.h"

#include "AiFactory.h"
#include "Config.h"
#include "DatabaseEnv.h"
#include "Event.h"
#include "Item.h"
#include "ItemTemplate.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Opcodes.h"
#include "Pet.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "Playerbots.h"
#include "Random.h"
#include "ScriptMgr.h"
#include "SharedDefines.h"
#include "Spell.h"
#include "SpellAuraDefines.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "StringFormat.h"
#include "WorldPacket.h"
#include "WorldSession.h"

#include <algorithm>
#include <array>
#include <iterator>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace
{
    constexpr uint32 SPELL_PVP_TRINKET = 42292;
    constexpr uint32 TICK_MS = 250;
    constexpr uint32 FREEZE_MS = 400; // AI freeze, re-asserted every tick while wanted
    constexpr std::size_t CLASS_SLOTS = 12;

    // ------------------------------------------------------------------------------------------------------------
    // Config

    enum class Cond : uint8
    {
        None,
        Late,   // prep: only during the countdown
        Hit,    // anti-stealth: only once the opener landed (opponent visible, close, on us)
        Once,   // anti-stealth: at most once per duel
        NoPet,  // only without a pet out
        MainHand, // only if the main hand weapon has no temporary enchant (imbues)
        Snared, // only while snared
    };

    struct Entry
    {
        std::vector<std::string> alts; // spell names (first castable wins) or one playerbots action name
        uint8 specMask = 7;           // bit n = talent tab n (from "@1/2/3")
        Cond cond = Cond::None;
        bool action = false;          // "action:<playerbots action>"
        std::string raw;
    };

    struct PrepCfg
    {
        bool enable = true;
        bool playerDuels = true;
        bool root = true;
        bool antiEnable = true;
        bool petAutocast = true;  // BotTactics.Pet.WaterboltAutocast
        bool debug = false;
        uint32 acceptMinMs = 2000, acceptMaxMs = 4000, maxPrepMs = 6000, antiMs = 30000;
        std::array<std::vector<Entry>, CLASS_SLOTS> prep;
        std::array<std::vector<Entry>, CLASS_SLOTS> anti;
        bool loaded = false;
    } cfg;

    struct ClassDefaults
    {
        char const* key;
        uint8 cls;
        char const* prep;
        char const* anti;
    };

    // WotLK names as playerbots resolves them ("spell id" value: highest known rank). Talent tabs: Warrior
    // arms/fury/prot, Paladin holy/prot/ret, Priest disc/holy/shadow, Mage arcane/fire/frost, Shaman ele/enh/resto,
    // Druid balance/feral/resto, DK blood/frost/unholy.
    constexpr ClassDefaults CLASS_DEFAULTS[] = {
        {"Warrior", CLASS_WARRIOR, "battle stance@1/2, defensive stance@3, battle shout|commanding shout",
         "hit:intimidating shout"},
        {"Paladin", CLASS_PALADIN,
         "devotion aura@1/2, retribution aura|devotion aura@3, blessing of kings|blessing of might|blessing of "
         "wisdom, seal of light|seal of wisdom|seal of righteousness@1, seal of vengeance|seal of righteousness@2, "
         "seal of command|seal of vengeance|seal of righteousness@3, late:sacred shield, late:divine plea@2/3",
         "sacred shield, hit:divine protection, snared:hand of freedom"},
        {"Hunter", CLASS_HUNTER,
         "nopet:call pet|revive pet, aspect of the dragonhawk|aspect of the hawk|aspect of the monkey",
         "flare, hit:deterrence|disengage"},
        {"Rogue", CLASS_ROGUE, "action:apply poison, late:stealth", "hit:evasion"},
        {"Priest", CLASS_PRIEST,
         "power word: fortitude|prayer of fortitude, inner fire, shadowform@3, late:power word: shield",
         "power word: shield, hit:psychic scream"},
        {"DeathKnight", CLASS_DEATH_KNIGHT,
         "blood presence@1, frost presence@2, unholy presence@3, horn of winter, bone shield",
         "bone shield, hit:icebound fortitude"},
        {"Shaman", CLASS_SHAMAN,
         "lightning shield|water shield@1/2, water shield|lightning shield@3, mh:flametongue weapon|rockbiter "
         "weapon@1, mh:windfury weapon|flametongue weapon|rockbiter weapon@2, mh:earthliving weapon|flametongue "
         "weapon@3",
         "lightning shield|water shield, hit:frost shock"},
        {"Mage", CLASS_MAGE,
         "molten armor|mage armor|frost armor@1/2, ice armor|molten armor|frost armor@3, arcane intellect|arcane "
         "brilliance, late:ice barrier|mana shield",
         "ice barrier|mana shield, hit:frost nova, hit:blink"},
        {"Warlock", CLASS_WARLOCK,
         "fel armor|demon armor|demon skin, nopet:summon felguard|summon felhunter|summon succubus|summon "
         "voidwalker|summon imp, soul link",
         "hit:death coil|howl of terror"},
        {"Druid", CLASS_DRUID,
         "mark of the wild|gift of the wild, thorns, moonkin form@1, cat form@2, late:prowl@2", "hit:barkskin"},
    };

    std::string Trim(std::string const& s)
    {
        std::size_t b = s.find_first_not_of(" \t");
        if (b == std::string::npos)
            return "";
        std::size_t e = s.find_last_not_of(" \t");
        return s.substr(b, e - b + 1);
    }

    std::string Lower(std::string s)
    {
        for (char& c : s)
            if (c >= 'A' && c <= 'Z')
                c = char(c - 'A' + 'a');
        return s;
    }

    std::vector<Entry> ParseList(std::string const& csv)
    {
        std::vector<Entry> out;
        std::vector<std::string> parts;
        std::string cur;
        for (char c : csv)
        {
            if (c == ',')
            {
                parts.push_back(cur);
                cur.clear();
            }
            else
                cur.push_back(c);
        }
        parts.push_back(cur);
        for (std::string part : parts)
        {
            part = Lower(Trim(part));
            if (part.empty())
                continue;
            Entry e;
            e.raw = part;
            // prefixes "late:", "hit:", "once:", "nopet:", "mh:", "snared:", "action:"
            for (;;)
            {
                std::size_t colon = part.find(':');
                if (colon == std::string::npos)
                    break;
                std::string p = Trim(part.substr(0, colon));
                if (p == "late")
                    e.cond = Cond::Late;
                else if (p == "hit")
                    e.cond = Cond::Hit;
                else if (p == "once")
                    e.cond = Cond::Once;
                else if (p == "nopet")
                    e.cond = Cond::NoPet;
                else if (p == "mh")
                    e.cond = Cond::MainHand;
                else if (p == "snared")
                    e.cond = Cond::Snared;
                else if (p == "action")
                    e.action = true;
                else
                    break; // part of a spell name ("power word: shield")
                part = Trim(part.substr(colon + 1));
            }
            std::size_t at = part.rfind('@');
            if (at != std::string::npos)
            {
                uint8 mask = 0;
                for (char c : part.substr(at + 1))
                    if (c >= '1' && c <= '3')
                        mask |= uint8(1u << (c - '1'));
                e.specMask = mask ? mask : 7;
                part = Trim(part.substr(0, at));
            }
            std::string alt;
            for (char c : part + "|")
            {
                if (c == '|')
                {
                    alt = Trim(alt);
                    if (!alt.empty())
                        e.alts.push_back(alt);
                    alt.clear();
                }
                else
                    alt.push_back(c);
            }
            if (!e.alts.empty())
                out.push_back(e);
        }
        return out;
    }

    void LoadConfig()
    {
        cfg.enable = sConfigMgr->GetOption<bool>("BotTactics.Gate.Prep.Enable", true);
        cfg.playerDuels = sConfigMgr->GetOption<bool>("BotTactics.Gate.Prep.PlayerDuels", true);
        cfg.root = sConfigMgr->GetOption<bool>("BotTactics.Gate.Prep.Root", true);
        cfg.acceptMinMs = std::min<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.Gate.Prep.AcceptDelayMinMs", 2000), 10000);
        cfg.acceptMaxMs = std::clamp<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.Gate.Prep.AcceptDelayMaxMs", 4000),
                                             cfg.acceptMinMs, 10000);
        cfg.maxPrepMs = std::clamp<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.Gate.Prep.MaxSecs", 6), 1, 20) * 1000;
        cfg.antiEnable = sConfigMgr->GetOption<bool>("BotTactics.Gate.AntiStealth.Enable", true);
        cfg.petAutocast = sConfigMgr->GetOption<bool>("BotTactics.Pet.WaterboltAutocast", true);
        cfg.antiMs = std::clamp<uint32>(sConfigMgr->GetOption<uint32>("BotTactics.Gate.AntiStealth.Secs", 30), 3, 120) * 1000;
        cfg.debug = sConfigMgr->GetOption<bool>("BotTactics.Debug", false);
        for (ClassDefaults const& d : CLASS_DEFAULTS)
        {
            cfg.prep[d.cls] =
                ParseList(sConfigMgr->GetOption<std::string>(std::string("BotTactics.Gate.Prep.") + d.key, d.prep));
            cfg.anti[d.cls] = ParseList(
                sConfigMgr->GetOption<std::string>(std::string("BotTactics.Gate.AntiStealth.") + d.key, d.anti));
            if (cfg.debug)
                LOG_INFO("module", "[DuelPrep] {}: {} prep entries, {} anti-stealth entries", d.key,
                         uint32(cfg.prep[d.cls].size()), uint32(cfg.anti[d.cls].size()));
        }
        cfg.loaded = true;
        LOG_INFO("module", "[DuelPrep] config: prep={} playerDuels={} root={} acceptDelay={}-{}ms maxPrep={}s "
                 "antiStealth={} ({}s)",
                 cfg.enable, cfg.playerDuels, cfg.root, cfg.acceptMinMs, cfg.acceptMaxMs, cfg.maxPrepMs / 1000,
                 cfg.antiEnable, cfg.antiMs / 1000);
    }

    // ------------------------------------------------------------------------------------------------------------
    // Hooks (map threads) -> world thread

    struct ReqEv
    {
        ObjectGuid bot;
        ObjectGuid opp;
    };

    std::mutex g_mx;
    std::vector<ReqEv> g_reqs;                 // under g_mx
    std::unordered_set<uint64> g_rootedRaw;    // under g_mx: bots rooted by a prep session

    // ------------------------------------------------------------------------------------------------------------
    // Sessions (world thread)

    struct Sess
    {
        ObjectGuid bot, opp;
        DuelPrep::Kind kind = DuelPrep::Kind::Gate;
        uint64 t0 = 0;
        uint64 acceptAt = 0;
        bool accepted = false;  // PlayerChallenged: accept sent (or the AI did it)
        bool sawDuel = false;
        bool started = false;   // duel in progress
        bool earlyDone = false;
        bool anti = false;
        uint64 antiUntil = 0, seenT = 0;
        std::vector<uint8> prepTries;
        std::vector<uint8> antiTries;
    };

    std::unordered_map<uint64, Sess> g_sess;
    uint64 g_now = 0;
    uint64 g_lastTick = 0;

    std::vector<uint32> g_trinkets; // item entries with on-use 42292, best item level first
    bool g_trinketsLoaded = false;

    template <typename... Args>
    void DLog(Args&&... args)
    {
        if (cfg.debug)
            LOG_INFO("module", "[DuelPrep] {}", Acore::StringFormat(std::forward<Args>(args)...));
    }

    Player* FindP(ObjectGuid const& guid)
    {
        return guid.IsEmpty() ? nullptr : ObjectAccessor::FindConnectedPlayer(guid);
    }

    bool IsHumanP(Player* p)
    {
        return p && p->GetSession() && (IsRealPlayer(p) || IsSelfBot(p));
    }

    // A bot mage's permanent Water Elemental (Glyph of Eternal Water, entry 37994) comes out with Waterbolt autocast OFF
    // (pet_spell.active 129; only the factory toggles autocast, and only for hunter / warlock pets). PetAI::_canMeleeAttack
    // then finds no autocast spell for it: the elemental follows its target but never casts and never swings (recording
    // pduel_20261118_104023_Red_vs_Blue: 43 s, 0 damage, never in combat). Switch it on (saved with the pet).
    void EnsurePetAutocast(Player* p)
    {
        if (!cfg.petAutocast || !p || !GET_PLAYERBOT_AI(p))
            return;
        Pet* pet = p->GetPet();
        if (!pet || pet->GetEntry() != 37994 /*NPC_WATER_ELEMENTAL_PERM*/)
            return;
        for (uint32 sid : {72898u, 31707u})  // Waterbolt (Eternal Water pet / classic)
        {
            if (!pet->HasSpell(sid) ||
                std::find(pet->m_autospells.begin(), pet->m_autospells.end(), sid) != pet->m_autospells.end())
                continue;
            if (SpellInfo const* si = sSpellMgr->GetSpellInfo(sid))
                pet->ToggleAutocast(si, true);
        }
    }

    char const* KindName(DuelPrep::Kind k)
    {
        switch (k)
        {
            case DuelPrep::Kind::PlayerChallenged: return "player challenge";
            case DuelPrep::Kind::BotChallenger: return "bot challenges player";
            case DuelPrep::Kind::Gate: return "gate pair";
        }
        return "?";
    }

    uint32 SpellIdOf(PlayerbotAI* ai, std::string const& name)
    {
        return ai->GetAiObjectContext()->GetValue<uint32>("spell id", name)->Get();
    }

    void SetRoot(Player* b, bool on)
    {
        if (on)
        {
            if (!b->HasUnitState(UNIT_STATE_ROOT))
            {
                b->StopMoving();
                b->SetControlled(true, UNIT_STATE_ROOT);
            }
            std::lock_guard<std::mutex> lock(g_mx);
            g_rootedRaw.insert(b->GetGUID().GetRawValue());
            return;
        }
        bool had;
        {
            std::lock_guard<std::mutex> lock(g_mx);
            had = g_rootedRaw.erase(b->GetGUID().GetRawValue()) != 0;
        }
        if (had)
            b->SetControlled(false, UNIT_STATE_ROOT); // keeps a real root aura in place
    }

    // Mounted / vehicle / travel form / sitting: make the bot fight-ready.
    void Ready(Player* b)
    {
        if (b->IsMounted())
        {
            b->Dismount();
            b->RemoveAurasByType(SPELL_AURA_MOUNTED);
        }
        if (Spell* cur = b->GetCurrentSpell(CURRENT_GENERIC_SPELL))
            if (cur->GetSpellInfo() && cur->GetSpellInfo()->HasAura(SPELL_AURA_MOUNTED))
                b->InterruptSpell(CURRENT_GENERIC_SPELL);
        if (b->GetVehicle())
            b->ExitVehicle();
        switch (b->GetShapeshiftForm())
        {
            case FORM_TRAVEL:
            case FORM_AQUA:
            case FORM_FLIGHT:
            case FORM_FLIGHT_EPIC:
            case FORM_GHOSTWOLF:
                b->RemoveAurasByType(SPELL_AURA_MOD_SHAPESHIFT);
                break;
            default:
                break;
        }
        if (!b->IsStandState())
            b->SetStandState(UNIT_STAND_STATE_STAND); // removes food / drink (AURA_INTERRUPT_FLAG_NOT_SEATED)
    }

    void Freeze(Player* b)
    {
        if (PlayerbotAI* ai = GET_PLAYERBOT_AI(b))
            ai->SetNextCheckDelay(FREEZE_MS);
    }

    uint8 SpecBit(Player* b)
    {
        uint8 tab = AiFactory::GetPlayerSpecTab(b);
        return uint8(1u << std::min<uint8>(tab, 2));
    }

    bool CondOk(Entry const& e, Player* b, bool hit)
    {
        switch (e.cond)
        {
            case Cond::NoPet: return !b->GetPet();
            case Cond::MainHand:
            {
                Item* w = b->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_MAINHAND);
                return w && w->GetEnchantmentId(TEMP_ENCHANTMENT_SLOT) == 0;
            }
            case Cond::Snared: return b->HasAuraType(SPELL_AURA_MOD_DECREASE_SPEED) || b->HasAuraType(SPELL_AURA_MOD_ROOT);
            case Cond::Hit: return hit;
            default: return true;
        }
    }

    enum class CastRes : uint8
    {
        Skip,  // satisfied / impossible: go on with the next entry
        Wait,  // GCD / cast running: stop for this tick
        Cast,  // a cast was attempted: stop for this tick
    };

    // One entry: first castable alternative. ok = the cast went off.
    CastRes TryEntry(PlayerbotAI* ai, Player* b, Player* opp, bool oppVisible, Entry const& e, uint8& tries,
                     char const* what, std::string& castName, bool& ok)
    {
        if (tries >= 2)
            return CastRes::Skip;
        if (e.action)
        {
            ok = ai->DoSpecificAction(e.alts.front(), Event(), true);
            castName = "action " + e.alts.front();
            tries = 2; // actions run once
            return CastRes::Cast;
        }
        for (std::string const& n : e.alts)
            if (ai->HasAura(n, b))
                return CastRes::Skip; // already active
        for (std::string const& n : e.alts)
        {
            uint32 id = SpellIdOf(ai, n);
            if (!id || !b->HasSpell(id) || b->HasSpellCooldown(id))
                continue;
            SpellInfo const* info = sSpellMgr->GetSpellInfo(id);
            if (!info)
                continue;
            bool dest = info->Targets & TARGET_FLAG_DEST_LOCATION;
            Unit* target = b;
            if (!dest && !info->IsPositive() && info->NeedsExplicitUnitTarget())
            {
                if (!opp || !oppVisible)
                    continue;
                target = opp;
            }
            if (!dest && !ai->CanCastSpell(n, target))
                continue;
            if (b->GetGlobalCooldownMgr().HasGlobalCooldown(info))
                return CastRes::Wait;
            ok = dest ? ai->CastSpell(id, b->GetPositionX(), b->GetPositionY(), b->GetPositionZ())
                      : ai->CastSpell(n, target);
            if (!ok)
                ++tries;
            castName = n;
            (void)what;
            return CastRes::Cast;
        }
        tries = 2; // nothing castable now (unknown, no pet ...): do not look at it again this session
        return CastRes::Skip;
    }

    // Returns true when no eligible entry is left (all satisfied / impossible).
    bool RunPrep(Sess& s, PlayerbotAI* ai, Player* b, Player* opp, bool lateOk)
    {
        uint8 cls = b->getClass();
        if (cls >= CLASS_SLOTS)
            return true;
        std::vector<Entry> const& list = cfg.prep[cls];
        s.prepTries.resize(list.size(), 0);
        if (b->IsNonMeleeSpellCast(false, false, true) || b->HasUnitState(UNIT_STATE_LOST_CONTROL))
            return false;
        uint8 spec = SpecBit(b);
        for (std::size_t i = 0; i < list.size(); ++i)
        {
            Entry const& e = list[i];
            if (!(e.specMask & spec) || !CondOk(e, b, false))
                continue;
            if (e.cond == Cond::Late && !lateOk)
                continue;
            std::string name;
            bool ok = false;
            CastRes r = TryEntry(ai, b, opp, true, e, s.prepTries[i], "prep", name, ok);
            if (r == CastRes::Wait)
                return false;
            if (r == CastRes::Cast)
            {
                DLog("{} ({}) prep cast '{}' -> {} ({}, {})", b->GetName(), uint32(cls), name, ok ? "ok" : "failed",
                     lateOk ? "countdown" : "before request", KindName(s.kind));
                return false;
            }
        }
        return true;
    }

    void RunAnti(Sess& s, PlayerbotAI* ai, Player* b, Player* opp)
    {
        uint8 cls = b->getClass();
        if (cls >= CLASS_SLOTS)
            return;
        std::vector<Entry> const& list = cfg.anti[cls];
        s.antiTries.resize(list.size(), 0);
        bool visible = b->CanSeeOrDetect(opp);
        if (visible && !s.seenT)
        {
            s.seenT = g_now;
            DLog("{} anti-stealth: {} is visible now ({:.1f} yd)", b->GetName(), opp->GetName(), b->GetExactDist(opp));
        }
        if (g_now >= s.antiUntil || (s.seenT && g_now - s.seenT > 8000))
        {
            s.anti = false;
            DLog("{} anti-stealth vs {} over", b->GetName(), opp->GetName());
            return;
        }
        if (b->IsNonMeleeSpellCast(false, false, true) || b->HasUnitState(UNIT_STATE_LOST_CONTROL))
            return; // stunned (cheap shot / sap): the PvP medallion is "bt pvp"'s call (bt break cc)
        bool hit = visible && b->GetExactDist(opp) <= 10.0f &&
                   (opp->GetVictim() == b || b->GetHealth() + b->GetMaxHealth() / 50 < b->GetMaxHealth());
        uint8 spec = SpecBit(b);
        for (std::size_t i = 0; i < list.size(); ++i)
        {
            Entry const& e = list[i];
            if (!(e.specMask & spec) || !CondOk(e, b, hit))
                continue;
            uint8& tries = s.antiTries[i];
            if ((e.cond == Cond::Hit || e.cond == Cond::Once) && tries >= 100)
                continue; // done for this duel
            uint8 t = tries >= 100 ? 0 : tries;
            std::string name;
            bool ok = false;
            CastRes r = TryEntry(ai, b, opp, visible, e, t, "anti", name, ok);
            if (r == CastRes::Wait)
                return;
            if (r == CastRes::Skip)
            {
                // "keep" entries are re-checked every tick (shield fell off ...); impossible hit/once ones too
                // (out of range now, may work later), so do not latch them
                continue;
            }
            tries = (ok && (e.cond == Cond::Hit || e.cond == Cond::Once)) ? 100 : t;
            DLog("{} ({}) anti-stealth vs {} ({}): '{}' -> {}", b->GetName(), uint32(cls), opp->GetName(),
                 visible ? (hit ? "opener landed" : "visible") : "stealthed", name, ok ? "ok" : "failed");
            return;
        }
    }

    void Finish(Sess& s, Player* b, char const* why)
    {
        if (b)
            SetRoot(b, false);
        else
        {
            std::lock_guard<std::mutex> lock(g_mx);
            g_rootedRaw.erase(s.bot.GetRawValue());
        }
        DLog("session {} ({}) ended: {}", b ? b->GetName() : std::string("?"), KindName(s.kind), why);
    }

    void Accept(Sess& s, Player* b, Player* opp)
    {
        s.accepted = true;
        PlayerbotAI* ai = GET_PLAYERBOT_AI(b);
        // stock rule (AcceptDuelAction): no duel below 90% health unless the challenger is the bot's master
        bool master = ai && ai->GetMaster() == opp;
        if (!master && b->GetHealthPct() < 90.0f)
        {
            WorldPacket packet(CMSG_DUEL_CANCELLED, 8);
            packet << b->GetGuidValue(PLAYER_DUEL_ARBITER);
            b->GetSession()->HandleDuelCancelledOpcode(packet);
            DLog("{} declines {}'s challenge ({:.0f}% health)", b->GetName(), opp->GetName(), b->GetHealthPct());
            return;
        }
        WorldPacket packet(CMSG_DUEL_ACCEPTED, 8);
        packet << b->GetGuidValue(PLAYER_DUEL_ARBITER);
        b->GetSession()->HandleDuelAcceptedOpcode(packet);
        DLog("{} accepts {}'s challenge after {} ms of prep", b->GetName(), opp->GetName(), uint32(g_now - s.t0));
    }

    // false = session over
    bool Step(Sess& s)
    {
        Player* b = FindP(s.bot);
        if (!b || !b->IsInWorld() || b->IsBeingTeleported() || b->IsInFlight())
        {
            Finish(s, b && b->IsInWorld() ? b : nullptr, "bot gone / teleporting");
            return false;
        }
        PlayerbotAI* ai = GET_PLAYERBOT_AI(b);
        Player* o = FindP(s.opp);
        if (!ai || !b->IsAlive() || !o || !o->IsInWorld() || o->GetMapId() != b->GetMapId())
        {
            Finish(s, b, "bot / opponent gone");
            return false;
        }
        bool ours = b->duel && b->duel->Opponent == o;
        DuelState st = ours ? b->duel->State : DUEL_STATE_COMPLETED;
        if (ours)
            s.sawDuel = true;
        if (!ours)
        {
            if (s.sawDuel || s.kind == DuelPrep::Kind::PlayerChallenged)
            {
                Finish(s, b, s.started ? "duel over" : "request cancelled");
                return false;
            }
            uint64 limit = s.kind == DuelPrep::Kind::Gate ? cfg.maxPrepMs + 25000 : 90000;
            if (g_now - s.t0 > limit)
            {
                Finish(s, b, "no duel came");
                return false;
            }
        }
        if (st == DUEL_STATE_IN_PROGRESS)
        {
            if (!s.started)
            {
                s.started = true;
                SetRoot(b, false);
                bool hidden = (o->HasStealthAura() || o->HasInvisibilityAura()) && !b->CanSeeOrDetect(o);
                if (cfg.antiEnable && hidden)
                {
                    s.anti = true;
                    s.antiUntil = g_now + cfg.antiMs;
                    DLog("{} duel vs {} started, opponent stealthed: anti-stealth for {} s", b->GetName(), o->GetName(),
                         cfg.antiMs / 1000);
                }
            }
            if (!s.anti)
            {
                Finish(s, b, "duel started");
                return false;
            }
            RunAnti(s, ai, b, o);
            return true;
        }
        // not running yet: ready + rooted + buffing
        Ready(b);
        if (cfg.root)
            SetRoot(b, true);
        bool countdown = st == DUEL_STATE_COUNTDOWN;
        if (s.kind == DuelPrep::Kind::PlayerChallenged && !s.accepted)
        {
            if (st != DUEL_STATE_CHALLENGED)
                s.accepted = true; // the AI accepted on its own (woke up early): just keep buffing
            else
                Freeze(b);
        }
        if (s.kind == DuelPrep::Kind::Gate && !ours)
            Freeze(b); // pre-request phase only: no request packet pending
        bool done = RunPrep(s, ai, b, o, countdown);
        if (!countdown)
            s.earlyDone = done;
        if (s.kind == DuelPrep::Kind::PlayerChallenged && !s.accepted && st == DUEL_STATE_CHALLENGED)
        {
            uint64 waited = g_now - s.t0;
            if (waited >= s.acceptAt || (done && waited >= cfg.acceptMinMs))
                Accept(s, b, o);
        }
        return true;
    }

    void StartSession(Player* bot, Player* opp, DuelPrep::Kind kind)
    {
        uint64 raw = bot->GetGUID().GetRawValue();
        auto it = g_sess.find(raw);
        if (it != g_sess.end())
        {
            Finish(it->second, bot, "restarted");
            g_sess.erase(it);
        }
        Sess s;
        s.bot = bot->GetGUID();
        s.opp = opp->GetGUID();
        s.kind = kind;
        s.t0 = g_now;
        s.acceptAt = urand(cfg.acceptMinMs, cfg.acceptMaxMs);
        if (bot->IsNonMeleeSpellCast(false, false, true))
            bot->InterruptNonMeleeSpells(false); // hearthstone, crafting, a long heal on someone else ...
        Ready(bot);
        bot->SetFacingToObject(opp);
        g_sess[raw] = s;
        DLog("prep {} vs {} ({}){}", bot->GetName(), opp->GetName(), KindName(kind),
             kind == DuelPrep::Kind::PlayerChallenged
                 ? Acore::StringFormat(", accept in {}-{} ms", cfg.acceptMinMs, s.acceptAt).c_str()
                 : "");
    }

    void Tick()
    {
        std::vector<ReqEv> evs;
        {
            std::lock_guard<std::mutex> lock(g_mx);
            evs.swap(g_reqs);
        }
        for (ReqEv const& ev : evs)
        {
            Player* b = FindP(ev.bot);
            Player* o = FindP(ev.opp);
            if (!b || !o || !b->IsInWorld() || !b->duel || b->duel->Opponent != o ||
                b->duel->State != DUEL_STATE_CHALLENGED)
                continue;
            StartSession(b, o, DuelPrep::Kind::PlayerChallenged);
        }
        for (auto it = g_sess.begin(); it != g_sess.end();)
            it = Step(it->second) ? std::next(it) : g_sess.erase(it);
    }

    // ------------------------------------------------------------------------------------------------------------
    // PvP medallion

    void LoadTrinkets()
    {
        g_trinketsLoaded = true;
        g_trinkets.clear();
        QueryResult r = WorldDatabase.Query(
            "SELECT `entry` FROM `item_template` WHERE "
            "(`spellid_1` = {0} AND `spelltrigger_1` = 0) OR (`spellid_2` = {0} AND `spelltrigger_2` = 0) OR "
            "(`spellid_3` = {0} AND `spelltrigger_3` = 0) OR (`spellid_4` = {0} AND `spelltrigger_4` = 0) OR "
            "(`spellid_5` = {0} AND `spelltrigger_5` = 0)",
            SPELL_PVP_TRINKET);
        if (r)
        {
            do
            {
                uint32 entry = r->Fetch()[0].Get<uint32>();
                ItemTemplate const* proto = sObjectMgr->GetItemTemplate(entry);
                if (proto && proto->InventoryType == INVTYPE_TRINKET)
                    g_trinkets.push_back(entry);
            } while (r->NextRow());
        }
        std::sort(g_trinkets.begin(), g_trinkets.end(), [](uint32 l, uint32 r2)
        {
            ItemTemplate const* a = sObjectMgr->GetItemTemplate(l);
            ItemTemplate const* b = sObjectMgr->GetItemTemplate(r2);
            if (a->ItemLevel != b->ItemLevel)
                return a->ItemLevel > b->ItemLevel;
            return l < r2;
        });
        uint32 minLvl = 0;
        for (uint32 e : g_trinkets)
        {
            uint32 lvl = sObjectMgr->GetItemTemplate(e)->RequiredLevel;
            minLvl = minLvl ? std::min(minLvl, lvl) : lvl;
        }
        LOG_INFO("module", "[DuelPrep] {} PvP medallion items (on-use spell {}) found, lowest required level {}",
                 uint32(g_trinkets.size()), SPELL_PVP_TRINKET, minLvl);
    }

    bool IsPvpTrinket(ItemTemplate const* proto)
    {
        for (uint8 i = 0; i < MAX_ITEM_PROTO_SPELLS; ++i)
            if (proto->Spells[i].SpellId == int32(SPELL_PVP_TRINKET) &&
                proto->Spells[i].SpellTrigger == ITEM_SPELLTRIGGER_ON_USE)
                return true;
        return false;
    }
}

namespace DuelPrep
{
    bool Enabled()
    {
        if (!cfg.loaded)
            LoadConfig();
        return cfg.enable;
    }

    void Begin(Player* bot, Player* opponent, Kind kind)
    {
        if (!Enabled() || !bot || !opponent || !GET_PLAYERBOT_AI(bot))
            return;
        StartSession(bot, opponent, kind);
    }

    void End(ObjectGuid bot, char const* why)
    {
        auto it = g_sess.find(bot.GetRawValue());
        if (it == g_sess.end())
            return;
        Player* b = FindP(bot);
        Finish(it->second, b && b->IsInWorld() ? b : nullptr, why);
        g_sess.erase(it);
    }

    bool EarlyDone(ObjectGuid bot)
    {
        auto it = g_sess.find(bot.GetRawValue());
        return it == g_sess.end() || it->second.earlyDone;
    }

    bool HoldsAccept(ObjectGuid bot)
    {
        auto it = g_sess.find(bot.GetRawValue());
        return it != g_sess.end() && it->second.kind == Kind::PlayerChallenged && !it->second.accepted;
    }

    uint32 MaxPrepMs()
    {
        return cfg.maxPrepMs;
    }

    bool EnsurePvpTrinket(Player* bot)
    {
        if (!bot || !bot->IsInWorld())
            return false;
        if (!g_trinketsLoaded)
            LoadTrinkets();
        uint8 slots[2] = {EQUIPMENT_SLOT_TRINKET1, EQUIPMENT_SLOT_TRINKET2};
        for (uint8 slot : slots)
            if (Item* it = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                if (IsPvpTrinket(it->GetTemplate()))
                    return true;
        uint32 entry = 0;
        for (uint32 e : g_trinkets)
        {
            ItemTemplate const* proto = sObjectMgr->GetItemTemplate(e);
            if (proto && bot->CanUseItem(proto) == EQUIP_ERR_OK)
            {
                entry = e;
                break;
            }
        }
        if (!entry)
            return false; // below every medallion's level / class / race
        // the empty slot, else the weaker trinket
        uint8 slot = EQUIPMENT_SLOT_TRINKET1;
        Item* t1 = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_TRINKET1);
        Item* t2 = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_TRINKET2);
        if (!t1)
            slot = EQUIPMENT_SLOT_TRINKET1;
        else if (!t2)
            slot = EQUIPMENT_SLOT_TRINKET2;
        else if (t2->GetTemplate()->ItemLevel < t1->GetTemplate()->ItemLevel)
            slot = EQUIPMENT_SLOT_TRINKET2;
        std::string old = "-";
        if (Item* cur = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
        {
            old = cur->GetTemplate()->Name1;
            // keep the old trinket in the bags if there is room, else destroy it
            ItemPosCountVec dest;
            if (bot->CanStoreItem(NULL_BAG, NULL_SLOT, dest, cur, false) == EQUIP_ERR_OK)
            {
                bot->RemoveItem(INVENTORY_SLOT_BAG_0, slot, true);
                bot->StoreItem(dest, cur, true);
                old += " (to bags)";
            }
            else
            {
                bot->DestroyItem(INVENTORY_SLOT_BAG_0, slot, true);
                old += " (destroyed, bags full)";
            }
        }
        // a medallion of this entry in the bags (unique) would block the new one
        if (uint32 n = bot->GetItemCount(entry, false))
            bot->DestroyItemCount(entry, n, true);
        uint16 dest = 0;
        InventoryResult res = bot->CanEquipNewItem(slot, dest, entry, false);
        if (res != EQUIP_ERR_OK || !bot->EquipNewItem(dest, entry, true))
        {
            LOG_INFO("module", "[DuelPrep] {} (lvl {}): could not equip PvP trinket {} (error {})", bot->GetName(),
                     uint32(bot->GetLevel()), entry, uint32(res));
            return false;
        }
        DLog("{} (lvl {}) equipped PvP trinket {} '{}' in slot {}, replaced {}", bot->GetName(), uint32(bot->GetLevel()),
             entry, sObjectMgr->GetItemTemplate(entry)->Name1, uint32(slot), old);
        return true;
    }
}

// ----------------------------------------------------------------------------------------------------------------

class BotTacticsDuelPrepWorld : public WorldScript
{
public:
    BotTacticsDuelPrepWorld() : WorldScript("BotTacticsDuelPrepWorld", {WORLDHOOK_ON_UPDATE, WORLDHOOK_ON_AFTER_CONFIG_LOAD}) {}

    void OnAfterConfigLoad(bool /*reload*/) override { LoadConfig(); }

    void OnUpdate(uint32 diff) override
    {
        g_now += diff;
        if (!cfg.loaded)
            LoadConfig();
        if (g_now - g_lastTick < TICK_MS)
            return;
        g_lastTick = g_now;
        if (!cfg.enable)
        {
            // switched off by .reload config: let every bot go
            for (auto& [raw, s] : g_sess)
            {
                Player* b = FindP(s.bot);
                Finish(s, b && b->IsInWorld() ? b : nullptr, "prep disabled");
            }
            g_sess.clear();
            std::lock_guard<std::mutex> lock(g_mx);
            g_reqs.clear();
            return;
        }
        Tick();
    }
};

class BotTacticsDuelPrepPlayer : public PlayerScript
{
public:
    BotTacticsDuelPrepPlayer()
        : PlayerScript("BotTacticsDuelPrepPlayer", {PLAYERHOOK_ON_DUEL_REQUEST, PLAYERHOOK_ON_DUEL_START, PLAYERHOOK_ON_UPDATE})
    {
    }

    // Map thread (the challenger's map = the bot's map): freeze the bot's AI before it handles the queued
    // SMSG_DUEL_REQUESTED (AcceptDuelAction), the world tick takes over from here.
    void OnPlayerDuelRequest(Player* target, Player* challenger) override
    {
        if (!cfg.loaded || !cfg.enable || !cfg.playerDuels || !target || !challenger)
            return;
        if (!IsHumanP(challenger) || IsRealPlayer(target) || IsSelfBot(target))
            return;
        PlayerbotAI* ai = GET_PLAYERBOT_AI(target);
        if (!ai)
            return;
        if (cfg.acceptMaxMs && !target->IsInCombat())
            ai->SetNextCheckDelay(FREEZE_MS + TICK_MS * 2);
        std::lock_guard<std::mutex> lock(g_mx);
        if (g_reqs.size() < 1024)
            g_reqs.push_back({target->GetGUID(), challenger->GetGUID()});
    }

    // Every map tick, mages only (a pointer compare + a short vector scan): any bot mage whose permanent Water Elemental
    // has Waterbolt autocast off gets it switched on (arena, world PvP, PvE; after summon / login).
    void OnPlayerUpdate(Player* p, uint32 /*diff*/) override
    {
        if (p && p->getClass() == CLASS_MAGE && p->GetPet())
            EnsurePetAutocast(p);
    }

    // Map thread, both duelists on this map: lift our prep root the moment the duel starts.
    void OnPlayerDuelStart(Player* p1, Player* p2) override
    {
        for (Player* p : {p1, p2})
        {
            if (!p)
                continue;
            EnsurePetAutocast(p);
            // (owner 2026-12-02, Yoko vs Cyan, pduel_121438/121520/121603: the Felhunter began the three duels at 40 /
            // 35 / 0% mana; nothing refilled a pet) every duelist's pet starts the duel with full health and power
            if (Pet* pet = p->GetPet())
                if (pet->IsAlive())
                {
                    pet->SetFullHealth();
                    Powers const pt = pet->getPowerType();
                    pet->SetPower(pt, pet->GetMaxPower(pt));
                    if (pt != POWER_MANA && pet->GetMaxPower(POWER_MANA))
                        pet->SetPower(POWER_MANA, pet->GetMaxPower(POWER_MANA));
                }
            bool had;
            {
                std::lock_guard<std::mutex> lock(g_mx);
                had = g_rootedRaw.erase(p->GetGUID().GetRawValue()) != 0;
            }
            if (had)
                p->SetControlled(false, UNIT_STATE_ROOT);
            // Safety net (owner 2026-11-24: Dalaran crowd bot Caerine fought a whole duel rooted - the gate spectator
            // hold and this prep root share UNIT_STATE_ROOT and one path left it set). A random bot in a duel is
            // never held by us: lift a root that no aura explains and the spectator "stay" strategy.
            if (PlayerbotAI* ai = GET_PLAYERBOT_AI(p); ai && sRandomPlayerbotMgr.IsRandomBot(p))
            {
                if (p->HasUnitState(UNIT_STATE_ROOT) && !p->HasAuraType(SPELL_AURA_MOD_ROOT))
                    p->SetControlled(false, UNIT_STATE_ROOT);
                if (ai->HasStrategy("stay", BOT_STATE_NON_COMBAT))
                    ai->ChangeStrategy("-stay", BOT_STATE_NON_COMBAT);
            }
        }
    }
};

void AddSC_bot_tactics_duel_prep()
{
    new BotTacticsDuelPrepWorld();
    new BotTacticsDuelPrepPlayer();
}
