/*
 * mod-bot-tactics - premade talent build lookup (header only).
 *
 * playerbots.conf numbers its premade builds per class (Playerbots.PremadeSpecName.<cls>.<n>). Builds
 * 0-2 are the "<tree> pve" builds, one per talent tree, so the benches used the tree index as the
 * premade index. The PvP builds sit at other indices and the layout differs per class (DK 4-6, mage
 * 4-6, druid 4 balance / 5 cat / 6 resto, most others 3-5). ResolvePvpPremade finds the PvP build for a
 * tree by name, the talent tree itself stays separate (gear and everything else key on it).
 */

#ifndef MOD_BOT_TACTICS_PREMADE_SPEC_H
#define MOD_BOT_TACTICS_PREMADE_SPEC_H

#include "PlayerbotAIConfig.h"
#include "Playerbots.h"

#include <algorithm>
#include <cctype>
#include <sstream>
#include <string>

namespace BotTacticsPremade
{
    inline std::string Lower(std::string s)
    {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
        return s;
    }

    inline std::string Name(uint8 cls, uint32 specNo)
    {
        if (cls >= MAX_CLASSES || specNo >= MAX_SPECNO)
            return std::string();
        return sPlayerbotAIConfig.PremadeSpecName[cls][specNo];
    }

    // True if the premade's name has the word "pvp".
    inline bool IsPvpName(std::string const& name)
    {
        std::istringstream in(Lower(name));
        std::string w;
        while (in >> w)
            if (w == "pvp")
                return true;
        return false;
    }

    // Talent points the premade puts into each tree at level 80 (the highest defined link <= 80).
    inline void TreePoints(uint8 cls, uint32 specNo, uint32 out[3])
    {
        out[0] = out[1] = out[2] = 0;
        if (cls >= MAX_CLASSES || specNo >= MAX_SPECNO)
            return;
        for (int level = 80; level > 0; --level)
        {
            auto const& order = sPlayerbotAIConfig.ParsedSpecLinkOrder[cls][specNo][level];
            if (order.empty())
                continue;
            for (std::vector<uint32> const& p : order)
                if (p.size() >= 4 && p[0] < 3)
                    out[p[0]] += p[3];
            return;
        }
    }

    // The PvP premade index for talent tree `tree` of class `cls`, or -1 if none is found.
    //   1. the premade named "<first word of the tree's PvE premade name> pvp" (premade `tree`);
    //   2. otherwise the PvP-named premade with most of its points in `tree` (most points wins).
    // `how` (optional) gets "name" or "points".
    inline int ResolvePvpPremade(uint8 cls, uint8 tree, std::string* how = nullptr)
    {
        if (cls >= MAX_CLASSES || tree > 2)
            return -1;
        std::istringstream in(Lower(Name(cls, tree)));
        std::string first;
        in >> first;
        if (!first.empty())
        {
            std::string want = first + " pvp";
            for (uint32 n = 0; n < MAX_SPECNO; ++n)
                if (Lower(Name(cls, n)) == want)
                {
                    if (how)
                        *how = "name";
                    return int(n);
                }
        }
        int best = -1;
        uint32 bestPts = 0;
        for (uint32 n = 0; n < MAX_SPECNO; ++n)
        {
            if (!IsPvpName(Name(cls, n)))
                continue;
            uint32 pts[3];
            TreePoints(cls, n, pts);
            uint32 total = pts[0] + pts[1] + pts[2];
            if (!total || pts[tree] * 2 <= total)
                continue;
            if (pts[tree] > bestPts)
            {
                best = int(n);
                bestPts = pts[tree];
            }
        }
        if (best >= 0 && how)
            *how = "points";
        return best;
    }
}

#endif
