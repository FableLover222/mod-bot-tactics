// Fight-recorder replay analysis (mod-bot-tactics FightRecorder): JSONL loader, anomaly detectors, scenario checks.
// C# 5 (Windows PowerShell Add-Type). Used by replay_anomalies.ps1 and scenarios.ps1.
using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Text;

namespace Replay
{
    // ---------------------------------------------------------------- tiny JSON parser
    public static class Json
    {
        public static object Parse(string s)
        {
            int i = 0;
            return Val(s, ref i);
        }

        static void Ws(string s, ref int i)
        {
            while (i < s.Length && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) i++;
        }

        static object Val(string s, ref int i)
        {
            Ws(s, ref i);
            if (i >= s.Length) return null;
            char c = s[i];
            if (c == '{')
            {
                var d = new Dictionary<string, object>();
                i++;
                Ws(s, ref i);
                if (s[i] == '}') { i++; return d; }
                while (true)
                {
                    Ws(s, ref i);
                    string k = Str(s, ref i);
                    Ws(s, ref i);
                    i++; // :
                    d[k] = Val(s, ref i);
                    Ws(s, ref i);
                    if (s[i] == ',') { i++; continue; }
                    i++; // }
                    return d;
                }
            }
            if (c == '[')
            {
                var l = new List<object>();
                i++;
                Ws(s, ref i);
                if (s[i] == ']') { i++; return l; }
                while (true)
                {
                    l.Add(Val(s, ref i));
                    Ws(s, ref i);
                    if (s[i] == ',') { i++; continue; }
                    i++;
                    return l;
                }
            }
            if (c == '"') return Str(s, ref i);
            if (c == 't') { i += 4; return 1.0; }
            if (c == 'f') { i += 5; return 0.0; }
            if (c == 'n') { i += 4; return null; }
            int st = i;
            while (i < s.Length && "+-0123456789.eE".IndexOf(s[i]) >= 0) i++;
            return double.Parse(s.Substring(st, i - st), CultureInfo.InvariantCulture);
        }

        static string Str(string s, ref int i)
        {
            i++; // "
            var sb = new StringBuilder();
            while (i < s.Length && s[i] != '"')
            {
                if (s[i] == '\\' && i + 1 < s.Length) { i++; sb.Append(s[i] == 'n' ? '\n' : s[i]); i++; continue; }
                sb.Append(s[i]);
                i++;
            }
            i++;
            return sb.ToString();
        }

        public static string Q(string s)
        {
            if (s == null) return "null";
            return "\"" + s.Replace("\\", "\\\\").Replace("\"", "\\\"") + "\"";
        }
    }

    // ---------------------------------------------------------------- model
    public class UnitInfo
    {
        public string Id, Name, Spec, Side;
        public bool Healer, Pet, Legacy, Brain;
        public string Cls { get { int c = Spec.IndexOf(':'); return c < 0 ? Spec : Spec.Substring(0, c); } }
        public int Tab { get { int c = Spec.IndexOf(':'); int t; return c >= 0 && int.TryParse(Spec.Substring(c + 1, 1), out t) ? t : -1; } }
        public string Key { get { return Spec + (Legacy ? "/legacy" : "") + (Brain ? "/brain" : ""); } }

        public bool IsMelee
        {
            get
            {
                if (Pet) return false;
                string c = Cls; int t = Tab;
                return c == "warrior" || c == "rogue" || c == "dk" || c == "deathknight" || (c == "paladin" && t == 2) ||
                       (c == "shaman" && t == 1) || (c == "druid" && t == 1);
            }
        }
        public bool IsRangedDps
        {
            get
            {
                if (Pet || Healer) return false;
                string c = Cls; int t = Tab;
                return c == "hunter" || c == "mage" || c == "warlock" || (c == "priest" && t == 2) ||
                       (c == "shaman" && t == 0) || (c == "druid" && t == 0);
            }
        }
        public bool IsCaster
        {
            get
            {
                if (Pet) return false;
                string c = Cls;
                return Healer || c == "mage" || c == "warlock" || c == "priest" || (c == "shaman" && Tab != 1) ||
                       (c == "druid" && Tab != 1);
            }
        }
        public bool IsDps { get { return !Pet && !Healer; } }
    }

    public class Sample
    {
        public int T;
        public string U;
        public bool Dead;
        public double X, Y, Z, O;
        public int Hp, Pw;
        public string Tg;
        public double D = -1, Dh = -1;
        public int Los = -1, Inf = -1, Lh = -1;
        public int Cs, Cr, Ch;
        public bool Aa, As;
        public string Mv, Mf, Cc;
        public int Ccr, Ccs, Rt, Sil, Dis, Sr = 100, Im, Ir = -1, Ik;
        public List<int> Df;
        public string Act, Trg;
        public bool HardCc { get { return Cc != null && Ccr > 0; } }
        public bool Slowed { get { return Sr < 100 || Rt > 0; } }
    }

    public class Ev
    {
        public int T;
        public string E, U, Tg, By, M, N;
        public int Sp, Ct, Self, Ld, Hcc, Int, Hard, D, Rm, Tsp;
        public double X, Y;
    }

    public class Match
    {
        public string Path, Id, MapKey, Result, Scenario, Pass, CompA, CompB;
        public int Dur, PvpMask, GoT = -1, EndT;
        public double Cx, Cy;
        public Dictionary<string, object> Hdr;
        public List<UnitInfo> Units = new List<UnitInfo>();
        public Dictionary<string, UnitInfo> ById = new Dictionary<string, UnitInfo>();
        public Dictionary<string, List<Sample>> S = new Dictionary<string, List<Sample>>();
        public List<Ev> Events = new List<Ev>();
        public Dictionary<int, double> IntRange = new Dictionary<int, double>();
        public SortedSet<int> Ticks = new SortedSet<int>();

        public UnitInfo Unit(string id)
        {
            UnitInfo u;
            if (id != null && ById.TryGetValue(id, out u)) return u;
            return null;
        }

        // owner of a pet id ("A1p" -> A1)
        public UnitInfo Owner(string id)
        {
            if (id == null) return null;
            UnitInfo u = Unit(id);
            if (u != null && !u.Pet) return u;
            if (id.EndsWith("p")) return Unit(id.Substring(0, id.Length - 1));
            return u;
        }

        public Sample At(string id, int t)
        {
            List<Sample> l;
            if (id == null || !S.TryGetValue(id, out l) || l.Count == 0) return null;
            int lo = 0, hi = l.Count - 1, best = -1;
            while (lo <= hi)
            {
                int m = (lo + hi) / 2;
                if (l[m].T <= t) { best = m; lo = m + 1; } else hi = m - 1;
            }
            return best < 0 ? null : l[best];
        }

        // last sample strictly before t
        public Sample Before(string id, int t) { return At(id, t - 1); }

        public static double Dist(Sample a, Sample b)
        {
            double dx = a.X - b.X, dy = a.Y - b.Y, dz = a.Z - b.Z;
            return Math.Sqrt(dx * dx + dy * dy + dz * dz);
        }

        public static bool Facing(Sample a, Sample b)
        {
            double ang = Math.Atan2(b.Y - a.Y, b.X - a.X) - a.O;
            while (ang > Math.PI) ang -= 2 * Math.PI;
            while (ang < -Math.PI) ang += 2 * Math.PI;
            return Math.Abs(ang) < Math.PI / 2;
        }

        public bool Enemy(string a, string b)
        {
            UnitInfo ua = Unit(a) ?? Owner(a), ub = Unit(b) ?? Owner(b);
            return ua != null && ub != null && ua.Side != ub.Side;
        }

        static int I(Dictionary<string, object> d, string k, int def) { object v; return d.TryGetValue(k, out v) && v is double ? (int)(double)v : def; }
        static double Dbl(Dictionary<string, object> d, string k, double def) { object v; return d.TryGetValue(k, out v) && v is double ? (double)v : def; }
        static string Sx(Dictionary<string, object> d, string k) { object v; return d.TryGetValue(k, out v) ? v as string : null; }

        public static Match Load(string path)
        {
            var m = new Match();
            m.Path = path;
            foreach (string line in File.ReadLines(path))
            {
                if (line.Length < 2) continue;
                Dictionary<string, object> d;
                try { d = Json.Parse(line) as Dictionary<string, object>; } catch { continue; }
                if (d == null) continue;
                if (d.ContainsKey("hdr"))
                {
                    m.Hdr = d;
                    m.Id = Sx(d, "match");
                    m.MapKey = Sx(d, "mapKey");
                    m.Scenario = Sx(d, "scenario");
                    m.Pass = Sx(d, "pass");
                    m.PvpMask = I(d, "pvpMask", -1);
                    var comp = d.ContainsKey("comp") ? d["comp"] as Dictionary<string, object> : null;
                    if (comp != null) { m.CompA = comp["A"] as string; m.CompB = comp["B"] as string; }
                    var c = d.ContainsKey("center") ? d["center"] as List<object> : null;
                    if (c != null) { m.Cx = (double)c[0]; m.Cy = (double)c[1]; }
                    var ir = d.ContainsKey("intRange") ? d["intRange"] as Dictionary<string, object> : null;
                    if (ir != null) foreach (var kv in ir) m.IntRange[int.Parse(kv.Key)] = (double)kv.Value;
                    var units = d["units"] as List<object>;
                    foreach (object o in units) m.AddUnit(o as Dictionary<string, object>);
                    continue;
                }
                if (d.ContainsKey("end")) { m.Result = Sx(d, "result"); m.Dur = I(d, "dur", 0); m.EndT = I(d, "t", 0); continue; }
                int t = I(d, "t", 0);
                if (d.ContainsKey("e"))
                {
                    var e = new Ev();
                    e.T = t; e.E = Sx(d, "e"); e.U = Sx(d, "u"); e.Tg = Sx(d, "tg"); e.By = Sx(d, "by"); e.M = Sx(d, "m"); e.N = Sx(d, "n");
                    e.Sp = I(d, "sp", 0); e.Ct = I(d, "ct", 0); e.Self = I(d, "self", 0); e.Ld = I(d, "ld", 0); e.Hcc = I(d, "hcc", 0);
                    e.Int = I(d, "int", 0); e.Hard = I(d, "hard", 0); e.D = I(d, "d", 0); e.Rm = I(d, "rm", 0); e.Tsp = I(d, "tsp", 0);
                    e.X = Dbl(d, "x", 0); e.Y = Dbl(d, "y", 0);
                    m.Events.Add(e);
                    if (e.E == "mk" && e.N == "go" && m.GoT < 0) m.GoT = t;
                    if (e.E == "pet" && e.U != null && !m.ById.ContainsKey(e.U))
                    {
                        var pu = new UnitInfo(); pu.Id = e.U; pu.Name = Sx(d, "name"); pu.Spec = "pet"; pu.Pet = true;
                        UnitInfo ow = m.Unit(e.U.Substring(0, e.U.Length - 1));
                        pu.Side = ow != null ? ow.Side : "?"; pu.Legacy = ow != null && ow.Legacy;
                        m.Units.Add(pu); m.ById[pu.Id] = pu;
                    }
                    continue;
                }
                var s = new Sample();
                s.T = t; s.U = Sx(d, "u");
                if (s.U == null) continue;
                s.Dead = d.ContainsKey("dd") && !d.ContainsKey("x"); // dead samples carry only t,u,dd (v70 live samples had "dd" = damage done)
                s.X = Dbl(d, "x", 0); s.Y = Dbl(d, "y", 0); s.Z = Dbl(d, "z", 0); s.O = Dbl(d, "o", 0);
                s.Hp = I(d, "hp", s.Dead ? 0 : 100); s.Pw = I(d, "pw", 0); s.Tg = Sx(d, "tg");
                s.D = Dbl(d, "d", -1); s.Dh = Dbl(d, "dh", -1); s.Los = I(d, "los", -1); s.Inf = I(d, "inf", -1); s.Lh = I(d, "lh", -1);
                s.Cs = I(d, "cs", 0); s.Cr = I(d, "cr", 0); s.Ch = I(d, "ch", 0);
                s.As = d.ContainsKey("as");
                s.Mv = Sx(d, "mv"); s.Mf = Sx(d, "mf"); s.Cc = Sx(d, "cc");
                s.Ccr = I(d, "ccr", 0); s.Ccs = I(d, "ccs", 0); s.Rt = I(d, "rt", 0); s.Sil = I(d, "sil", 0); s.Dis = I(d, "dis", 0);
                s.Sr = I(d, "sr", 100); s.Im = I(d, "im", 0); s.Ir = I(d, "ir", -1); s.Ik = I(d, "ik", 0);
                s.Act = Sx(d, "act"); s.Trg = Sx(d, "trg");
                // "aa" = melee victim set (recorder v62); it only means swinging when the target is in melee range
                s.Aa = d.ContainsKey("aa") && s.D >= 0 && s.D <= 6.0;
                if (d.ContainsKey("df")) { s.Df = new List<int>(); foreach (object o in (List<object>)d["df"]) s.Df.Add((int)(double)o); }
                List<Sample> l;
                if (!m.S.TryGetValue(s.U, out l)) { l = new List<Sample>(); m.S[s.U] = l; }
                l.Add(s);
                m.Ticks.Add(t);
            }
            if (m.Hdr == null) return null;
            m.Events.Sort((a, b) => a.T.CompareTo(b.T));
            return m;
        }

        void AddUnit(Dictionary<string, object> d)
        {
            var u = new UnitInfo();
            u.Id = Sx(d, "id"); u.Name = Sx(d, "name"); u.Spec = Sx(d, "spec"); u.Side = Sx(d, "side");
            u.Healer = I(d, "healer", 0) == 1; u.Pet = I(d, "pet", 0) == 1;
            u.Legacy = PvpMask > 0 && (PvpMask & (u.Side == "A" ? 4 : 8)) != 0;
            // Stage 1 brain (mask 16 = A, 32 = B) drives only MM hunters and Disc priests
            u.Brain = PvpMask > 0 && (PvpMask & (u.Side == "A" ? 16 : 32)) != 0 && (u.Spec == "hunter:1" || u.Spec == "priest:0");
            Units.Add(u);
            ById[u.Id] = u;
        }

        public int StartT { get { return GoT >= 0 ? GoT : 0; } }

        public IEnumerable<UnitInfo> Players { get { return Units.Where(u => !u.Pet); } }

        // activity (own casts) times per unit
        public List<int> ActivityTimes(string id)
        {
            return Events.Where(e => e.U == id && (e.E == "ok" || e.E == "cs")).Select(e => e.T).ToList();
        }
    }

    // ---------------------------------------------------------------- anomalies
    public class Anomaly
    {
        public string Detector, Unit, Name, Key, Context, Match, File;
        public int T, DurMs;
    }

    public static class Detectors
    {
        public static readonly string[] Names = {
            "idle_in_melee", "backpedal_from_free_melee", "ranged_idle", "overlap_hard_cc", "hard_cc_no_effect",
            "cast_into_ready_interrupt", "healer_out_of_los", "team_split_target", "wasted_cc_break",
            "standing_in_melee_as_caster" };

        // escape / defensive spells (single-rank or max-rank ids) that end a "standing in melee" episode
        static readonly HashSet<int> Escapes = new HashSet<int> { 1953, 45438, 642, 47585, 33206, 10278, 1022, 5599, 1044,
            22812, 61336, 48707, 31224, 5277, 26669, 2983, 11305, 19263, 781, 5384, 51490, 59156, 59158, 59159,
            42917, 27088, 10230, 6131, 865, 122, 10890, 10888, 8124, 8122, 6215, 17928, 47860, 47859, 47847, 30283,
            44572, 31661, 42950, 42949, 33043, 64044, 15487, 33786, 53308, 61384, 53227, 50516, 49236, 47788, 20066, 853,
            5588, 5589, 10308, 48020, 58984 };

        static int Gcd = 200;

        public static List<Anomaly> Run(Match m)
        {
            var o = new List<Anomaly>();
            int t0 = m.StartT;
            foreach (UnitInfo u in m.Players)
            {
                List<Sample> ls;
                if (!m.S.TryGetValue(u.Id, out ls)) continue;
                var act = m.ActivityTimes(u.Id);
                var actSet = new SortedSet<int>(act);
                RunEpisode(m, u, ls, t0, o, "idle_in_melee", 1500, (s, prev) =>
                {
                    if (s.Dead || s.HardCc || s.Aa || s.As || s.Cs != 0 || s.Ch != 0) return null;
                    if (prev != null && actSet.GetViewBetween(prev.T + 1, s.T).Count > 0) return null;
                    Sample e = NearestEnemy(m, u, s, true);
                    if (e == null || Match.Dist(s, e) > 5.0) return null;
                    return "enemy " + e.U + " " + Fmt(Match.Dist(s, e)) + " yd, tg " + (s.Tg ?? "-") + Act(s);
                });
                RunEpisode(m, u, ls, t0, o, "backpedal_from_free_melee", 1000, (s, prev) =>
                {
                    if (s.Dead || s.Mv != "B") return null;
                    foreach (UnitInfo eu in m.Players)
                    {
                        if (eu.Side == u.Side || !eu.IsMelee) continue;
                        Sample e = m.At(eu.Id, s.T);
                        if (e == null || e.Dead || e.T != s.T) continue;
                        if (e.Slowed || e.HardCc) continue;
                        if (Match.Dist(s, e) <= 8.0) return "free melee " + eu.Id + " (" + eu.Spec + ") " + Fmt(Match.Dist(s, e)) + " yd" + Act(s);
                    }
                    return null;
                });
                if (u.IsRangedDps)
                {
                    double range = u.Cls == "hunter" ? 35 : 30;
                    RunEpisode(m, u, ls, t0, o, "ranged_idle", 2000, (s, prev) =>
                    {
                        if (s.Dead || s.HardCc || s.Sil > 0 || s.As || s.Cs != 0 || s.Ch != 0) return null;
                        // Stage 1: inside the 5.5 yd Auto Shot dead zone a meleeing hunter is not idle (melee contact)
                        if (s.Aa && s.D >= 0 && s.D < 5.5) return null;
                        if (prev != null && actSet.GetViewBetween(prev.T + 1, s.T).Count > 0) return null;
                        if (s.Tg == null || !m.Enemy(u.Id, s.Tg) || s.Los != 1 || s.D < 0 || s.D > range) return null;
                        Sample tg = m.At(s.Tg, s.T);
                        if (tg == null || tg.Dead) return null;
                        return "target " + s.Tg + " " + Fmt(s.D) + " yd LOS" + (s.Mv != null ? " moving " + s.Mv : "") + Act(s);
                    });
                }
                if (u.IsCaster)
                {
                    RunEpisode(m, u, ls, t0, o, "standing_in_melee_as_caster", 4000, (s, prev) =>
                    {
                        if (s.Dead || s.HardCc) return null;
                        Sample e = NearestEnemy(m, u, s, true);
                        if (e == null || Match.Dist(s, e) > 5.0) return null;
                        // peel / escape in the last 200 ms resets the episode
                        int from = prev != null ? prev.T + 1 : s.T - Gcd;
                        foreach (Ev ev in m.Events)
                        {
                            if (ev.T < from || ev.T > s.T) continue;
                            if (ev.E == "ok" && ev.U == u.Id && Escapes.Contains(ev.Sp)) return null;
                            if (ev.E == "aa" && ev.U == e.U) { UnitInfo by = m.Owner(ev.By); if (by != null && by.Side == u.Side) return null; }
                        }
                        return "melee " + e.U + " " + Fmt(Match.Dist(s, e)) + " yd, hp " + s.Hp + Act(s);
                    });
                }
                if (u.Healer)
                {
                    // a teammate below 50% out of the healer's LOS / range for > 3 s while the healer is free
                    foreach (UnitInfo mate in m.Players)
                    {
                        if (mate.Side != u.Side || mate.Id == u.Id) continue;
                        List<Sample> ml;
                        if (!m.S.TryGetValue(mate.Id, out ml)) continue;
                        UnitInfo healer = u;
                        RunEpisode(m, healer, ml, t0, o, "healer_out_of_los", 3000, (s, prev) =>
                        {
                            if (s.Dead || s.Hp >= 50) return null;
                            Sample h = m.At(healer.Id, s.T);
                            if (h == null || h.Dead || h.HardCc || h.Sil > 0) return null;
                            if (s.Lh == 1 && s.Dh >= 0 && s.Dh <= 40) return null;
                            return "teammate " + mate.Id + " (" + mate.Spec + ") hp " + s.Hp + (s.Lh == 0 ? " no LOS" : "") + " dist " + Fmt(s.Dh);
                        });
                    }
                    // long casts into a ready interrupt
                    foreach (Ev ev in m.Events)
                    {
                        if (ev.E != "cs" || ev.U != u.Id || ev.Ct < 1500 || ev.T < t0) continue;
                        Sample h = m.At(u.Id, ev.T);
                        if (h == null || h.Dead) continue;
                        foreach (UnitInfo eu in m.Players)
                        {
                            if (eu.Side == u.Side) continue;
                            Sample e = m.At(eu.Id, ev.T);
                            if (e == null || e.Dead || e.HardCc || e.Ir != 0 || e.Ik == 0) continue;
                            double r; if (!m.IntRange.TryGetValue(e.Ik, out r)) r = 5;
                            if (r < 5) r = 5;
                            double dist = Match.Dist(h, e);
                            if (dist > r + 1.5 || !Match.Facing(e, h)) continue;
                            o.Add(new Anomaly { Detector = "cast_into_ready_interrupt", Unit = u.Id, Name = u.Name, Key = u.Key, T = ev.T, DurMs = ev.Ct,
                                Context = "spell " + ev.Sp + " (" + ev.Ct + " ms) while " + eu.Id + " (" + eu.Spec + ") has interrupt " + e.Ik + " ready at " + Fmt(dist) + " yd, facing" });
                            break;
                        }
                    }
                }
            }
            // CC overlap / no effect
            foreach (Ev ev in m.Events)
            {
                if (ev.T < t0) continue;
                if (ev.E == "aa" && ev.Hard == 1)
                {
                    UnitInfo by = m.Owner(ev.By);
                    if (by == null || !m.Enemy(by.Id, ev.U)) continue;
                    Sample v = m.Before(ev.U, ev.T);
                    if (v == null || v.Dead || v.Ccr <= 500 || v.Ccs == ev.Sp) continue;
                    // already CC'd by > 500 ms of another hard CC
                    o.Add(new Anomaly { Detector = "overlap_hard_cc", Unit = by.Id, Name = by.Name, Key = by.Key, T = ev.T,
                        Context = "spell " + ev.Sp + " (" + ev.M + ") on " + ev.U + " which had " + v.Cc + " " + v.Ccs + " with " + v.Ccr + " ms left" + (ev.By != by.Id ? " (by pet)" : "") });
                }
                else if (ev.E == "ok" && ev.Hcc == 1 && ev.Tg != null && m.Enemy(ev.U, ev.Tg))
                {
                    // any hard CC aura on the target from the same unit (or its pet): Intimidating Shout casts 5246 but applies 20511
                    UnitInfo ow0 = m.Owner(ev.U);
                    bool landed = m.Events.Any(a => a.E == "aa" && a.U == ev.Tg && a.Hard == 1 && a.T >= ev.T - 50 && a.T <= ev.T + 1500 && m.Owner(a.By) == ow0);
                    if (!landed)
                    {
                        UnitInfo by = m.Owner(ev.U);
                        Sample v = m.Before(ev.Tg, ev.T);
                        o.Add(new Anomaly { Detector = "hard_cc_no_effect", Unit = by.Id, Name = by.Name, Key = by.Key, T = ev.T,
                            Context = "spell " + ev.Sp + " on " + ev.Tg + " had no CC aura (DR immune / immune / resisted)" + (v != null && v.HardCc ? ", target already " + v.Cc + " " + v.Ccr + " ms" : "") });
                    }
                }
                else if (ev.E == "brk")
                {
                    UnitInfo by = m.Owner(ev.U);
                    if (by == null) continue;
                    // the CC spell's own damage (Scatter Shot, projectile delay) is not a break
                    Ev evc = ev;
                    if (m.Events.Any(a => a.E == "ok" && a.U == evc.U && a.Sp == evc.Sp && a.T >= evc.T - 700 && a.T <= evc.T + 150)) continue;
                    o.Add(new Anomaly { Detector = "wasted_cc_break", Unit = by.Id, Name = by.Name, Key = by.Key, T = ev.T,
                        Context = (ev.U != by.Id ? "pet " : "") + "damage " + ev.Tg + " under own " + ev.Sp + " (by " + ev.By + (ev.By == by.Id ? ", self" : "") + ")" });
                }
            }
            // team split
            foreach (string side in new[] { "A", "B" })
            {
                var dps = m.Players.Where(u => u.Side == side && u.IsDps).ToList();
                if (dps.Count < 2) continue;
                int runStart = -1, last = -1; string ctx = null;
                foreach (int t in m.Ticks)
                {
                    if (t < t0) continue;
                    var tg = new List<string>();
                    bool cc = false;
                    foreach (UnitInfo u in dps)
                    {
                        Sample s = m.At(u.Id, t);
                        if (s == null || s.Dead || s.Tg == null || !m.Enemy(u.Id, s.Tg)) continue;
                        Sample ts = m.At(s.Tg, t);
                        if (ts != null && ts.HardCc) cc = true;
                        tg.Add(s.Tg);
                    }
                    bool split = tg.Count >= 2 && tg.Distinct().Count() > 1 && !cc;
                    if (split) { if (runStart < 0) { runStart = t; ctx = string.Join("/", dps.Select(u => u.Id + ">" + (m.At(u.Id, t) != null ? m.At(u.Id, t).Tg : "-"))); } last = t; }
                    else if (runStart >= 0) { Close(o, m, dps[0], "team_split_target", runStart, last, 4000, "team " + side + " " + ctx, "team" + side + ":" + string.Join("+", dps.Select(x => x.Key))); runStart = -1; }
                }
                if (runStart >= 0) Close(o, m, dps[0], "team_split_target", runStart, last, 4000, "team " + side + " " + ctx, "team" + side + ":" + string.Join("+", dps.Select(x => x.Key)));
            }
            foreach (var a in o) { a.Match = m.Id; a.File = System.IO.Path.GetFileName(m.Path); }
            return o;
        }

        static void Close(List<Anomaly> o, Match m, UnitInfo u, string det, int start, int last, int minMs, string ctx, string keyOverride)
        {
            // 200 ms samples: an episode counts when the condition held from the first to the last sample for >= minMs
            // (5 samples = 0.8 s span is not "> 1 s"; 6 samples = 1.0 s span is)
            int dur = last - start + 200;
            if (last - start < minMs) return;
            o.Add(new Anomaly { Detector = det, Unit = u.Id, Name = u.Name, Key = keyOverride ?? u.Key, T = start, DurMs = dur, Context = ctx });
        }

        // generic run-length episode detector over one unit's samples
        static void RunEpisode(Match m, UnitInfo u, List<Sample> ls, int t0, List<Anomaly> o, string det, int minMs,
                               Func<Sample, Sample, string> cond)
        {
            int start = -1, last = -1; string ctx = null; Sample prev = null;
            foreach (Sample s in ls)
            {
                if (s.T < t0) { prev = s; continue; }
                string c = cond(s, prev);
                bool gap = prev != null && s.T - prev.T > 600;
                if (c != null && !gap)
                {
                    if (start < 0) { start = s.T; ctx = c; }
                    last = s.T;
                }
                else
                {
                    if (start >= 0) Close(o, m, u, det, start, last, minMs, ctx, null);
                    start = -1;
                    if (c != null) { start = s.T; last = s.T; ctx = c; }
                }
                prev = s;
            }
            if (start >= 0) Close(o, m, u, det, start, last, minMs, ctx, null);
        }

        static Sample NearestEnemy(Match m, UnitInfo u, Sample s, bool meleeOnly)
        {
            Sample best = null; double bd = 1e9;
            foreach (UnitInfo eu in m.Players)
            {
                if (eu.Side == u.Side || (meleeOnly && !eu.IsMelee)) continue;
                Sample e = m.At(eu.Id, s.T);
                if (e == null || e.Dead || s.T - e.T > 300) continue;
                double d = Match.Dist(s, e);
                if (d < bd) { bd = d; best = e; }
            }
            return best;
        }

        static string Act(Sample s)
        {
            return "";
        }

        public static string Fmt(double d) { return d.ToString("0.0", CultureInfo.InvariantCulture); }
    }

    // ---------------------------------------------------------------- report
    public static class Report
    {
        public class Agg { public Dictionary<string, int> N = new Dictionary<string, int>(); public double AliveMin; public int Matches; }

        // alive minutes per unit after start
        public static double AliveMinutes(Match m, string id)
        {
            List<Sample> l;
            if (!m.S.TryGetValue(id, out l)) return 0;
            int n = l.Count(s => s.T >= m.StartT && !s.Dead);
            return n * 0.2 / 60.0;
        }

        public static string LastAct(Match m, string id, int t)
        {
            List<Sample> l;
            if (!m.S.TryGetValue(id, out l)) return "";
            for (int i = l.Count - 1; i >= 0; --i)
                if (l[i].T <= t && l[i].Act != null) return l[i].Act + " <- " + l[i].Trg + " @" + l[i].T;
            return "";
        }

        public static string WriteSidecar(Match m, List<Anomaly> a)
        {
            var sb = new StringBuilder();
            sb.Append("{\"match\":" + Json.Q(m.Id) + ",\"anomalies\":[");
            for (int i = 0; i < a.Count; ++i)
            {
                var x = a[i];
                sb.Append(i > 0 ? "," : "").Append("{\"d\":" + Json.Q(x.Detector) + ",\"u\":" + Json.Q(x.Unit) + ",\"t\":" + x.T +
                    ",\"dur\":" + x.DurMs + ",\"ctx\":" + Json.Q(x.Context) + "}");
            }
            sb.Append("]}");
            string p = m.Path.Substring(0, m.Path.Length - ".jsonl".Length) + ".anomalies.json";
            File.WriteAllText(p, sb.ToString());
            return p;
        }

        public static string Build(List<Match> ms, List<List<Anomaly>> all, int topPerMatch, bool perMatch)
        {
            var agg = new SortedDictionary<string, Agg>();
            for (int k = 0; k < ms.Count; ++k)
            {
                Match m = ms[k];
                foreach (UnitInfo u in m.Players)
                {
                    Agg g; if (!agg.TryGetValue(u.Key, out g)) { g = new Agg(); agg[u.Key] = g; }
                    g.AliveMin += AliveMinutes(m, u.Id);
                    g.Matches++;
                }
                foreach (Anomaly a in all[k])
                {
                    Agg g; if (!agg.TryGetValue(a.Key, out g)) { g = new Agg(); agg[a.Key] = g; }
                    int c; g.N.TryGetValue(a.Detector, out c); g.N[a.Detector] = c + 1;
                }
            }
            var sb = new StringBuilder();
            sb.AppendLine("# Replay anomalies");
            sb.AppendLine();
            sb.AppendLine("Matches: " + ms.Count + ", generated " + DateTime.Now.ToString("yyyy-MM-dd HH:mm") + ". Rate = episodes per alive-minute of that class:spec (count in brackets).");
            sb.AppendLine();
            sb.Append("| class:spec | matches | alive min |");
            foreach (string d in Detectors.Names) sb.Append(" " + d + " |");
            sb.AppendLine();
            sb.Append("|---|---|---|");
            foreach (string d in Detectors.Names) sb.Append("---|");
            sb.AppendLine();
            foreach (var kv in agg)
            {
                sb.Append("| " + kv.Key + " | " + kv.Value.Matches + " | " + kv.Value.AliveMin.ToString("0.0", CultureInfo.InvariantCulture) + " |");
                foreach (string d in Detectors.Names)
                {
                    int c; kv.Value.N.TryGetValue(d, out c);
                    if (c == 0) { sb.Append(" - |"); continue; }
                    double rate = kv.Value.AliveMin > 0 ? c / kv.Value.AliveMin : 0;
                    sb.Append(" " + rate.ToString("0.00", CultureInfo.InvariantCulture) + " (" + c + ") |");
                }
                sb.AppendLine();
            }
            // interrupts landed (info)
            sb.AppendLine();
            sb.AppendLine("Interrupts (info): attempts / landed on a cast, per class:spec");
            sb.AppendLine();
            var ints = new SortedDictionary<string, int[]>();
            foreach (Match m in ms)
                foreach (Ev e in m.Events)
                    if (e.E == "ia")
                    {
                        UnitInfo u = m.Owner(e.U); if (u == null) continue;
                        int[] v; if (!ints.TryGetValue(u.Key, out v)) { v = new int[2]; ints[u.Key] = v; }
                        v[0]++; if (e.Ld == 1) v[1]++;
                    }
            foreach (var kv in ints) sb.AppendLine("- " + kv.Key + ": " + kv.Value[0] + " / " + kv.Value[1]);
            if (perMatch)
            {
                sb.AppendLine();
                sb.AppendLine("## Per match (top " + topPerMatch + " longest episodes)");
                for (int k = 0; k < ms.Count; ++k)
                {
                    Match m = ms[k];
                    sb.AppendLine();
                    sb.AppendLine("### " + m.Id + " - " + m.CompA + " vs " + m.CompB + " - result " + m.Result + " in " + (m.Dur / 1000) + " s - " + all[k].Count + " anomalies");
                    var counts = all[k].GroupBy(a => a.Detector).Select(g => g.Key + " " + g.Count());
                    sb.AppendLine("counts: " + string.Join(", ", counts));
                    foreach (Anomaly a in all[k].OrderByDescending(a => a.DurMs).Take(topPerMatch))
                        sb.AppendLine("- t=" + (a.T / 1000.0).ToString("0.0", CultureInfo.InvariantCulture) + "s " + a.Detector + " " + a.Unit + " " + a.Name + " (" + a.Key + ")" +
                                      (a.DurMs > 0 ? " " + a.DurMs + " ms" : "") + ": " + a.Context + " | last action " + LastAct(m, a.Unit, a.T + a.DurMs));
                }
            }
            return sb.ToString();
        }
    }

    // ---------------------------------------------------------------- scenario checks
    public static class Scenarios
    {
        static readonly HashSet<int> HunterGap = new HashSet<int> { 781, 2974, 5116, 19503, 19263, 5384, 13809, 14311, 60192, 19577, 34490, 53271, 1499, 14310, 3045, 49067, 63672, 19306, 48998, 48999 };

        public class Res { public string Scenario, File; public bool Pass; public string Why; }

        public static Res Eval(Match m)
        {
            var r = new Res { Scenario = m.Scenario, File = System.IO.Path.GetFileName(m.Path), Pass = false };
            if (m.GoT < 0) { r.Why = "no 'go' mark (setup failed / aborted, result " + m.Result + ")"; return r; }
            int go = m.GoT;
            Func<string, int, List<Sample>> after = (id, ms) => { List<Sample> l; return m.S.TryGetValue(id, out l) ? l.Where(s => s.T >= go && s.T <= go + ms).ToList() : new List<Sample>(); };
            Func<string, int> maxBackpedal = id =>
            {
                int best = 0, run = -1, prevT = -1; // span first..last consecutive backward sample
                foreach (Sample s in after(id, 999999)) { if (s.Mv == "B" && !s.Dead) { if (run < 0) run = 0; else run += s.T - prevT; } else run = -1; if (run > best) best = run; prevT = s.T; }
                return best;
            };
            switch (m.Scenario)
            {
                case "hunter_vs_warrior_contact":
                {
                    bool contact = after("A1", 3000).Any(s => s.Aa) || m.Events.Any(e => e.E == "ok" && (e.U == "A1" || e.U == "A1p") && e.T >= go && e.T <= go + 3000 && HunterGap.Contains(e.Sp));
                    int bp = maxBackpedal("A1");
                    bool far = PairDist(m, "A1", "B1", go, go + 8000).Any(d => d > 8);
                    r.Pass = contact && bp < 1000 && far;
                    r.Why = (contact ? "" : "no melee / gap tool in 3 s; ") + (bp >= 1000 ? "backpedal " + bp + " ms; " : "") + (far ? "" : "never > 8 yd by 8 s; ") + "maxBackpedal " + bp;
                    break;
                }
                case "hunter_vs_slowed_warrior":
                {
                    int bp = maxBackpedal("A1");
                    bool far = PairDist(m, "A1", "B1", go, go + 12000).Any(d => d > 8);
                    // v62 recorder does not log Auto Shot hits (triggered flag): accept the auto-repeat state from the samples too
                    bool shot = m.Events.Any(e => e.E == "ok" && e.U == "A1" && e.Sp == 75 && e.T >= go) || after("A1", 12000).Any(s => s.As && s.D >= 0 && s.D <= 35);
                    var mv = after("A1", 12000).Where(s => s.Mv != null).ToList();
                    int fwd = mv.Count(s => s.Mv == "F");
                    r.Pass = bp < 1000 && far && shot;
                    r.Why = (bp >= 1000 ? "backpedal " + bp + " ms; " : "") + (far ? "" : "never > 8 yd; ") + (shot ? "" : "Auto Shot never on; ") + "moving samples F " + fwd + "/" + mv.Count;
                    break;
                }
                case "healer_under_dk":
                {
                    var anoms = Detectors.Run(m).Where(a => a.Detector == "cast_into_ready_interrupt" && a.Unit == "A1").ToList();
                    Sample death = m.S.ContainsKey("A1") ? m.S["A1"].FirstOrDefault(s => s.T >= go && s.Dead) : null;
                    int lived = (death != null ? death.T : (m.EndT > 0 ? m.EndT : go)) - go;
                    r.Pass = anoms.Count == 0 && lived > 20000;
                    r.Why = (anoms.Count > 0 ? anoms.Count + " long casts into a ready Mind Freeze (first t=" + anoms[0].T + "); " : "") + "survived " + (lived / 1000.0).ToString("0.0", CultureInfo.InvariantCulture) + " s" + (death == null ? " (alive)" : "");
                    break;
                }
                case "cc_no_overlap":
                {
                    var an = Detectors.Run(m).Where(a => a.Detector == "overlap_hard_cc" && m.Unit(a.Unit) != null && m.Unit(a.Unit).Side == "A").ToList();
                    int ccs = m.Events.Count(e => e.E == "aa" && e.Hard == 1 && e.U == "B1" && e.T >= go);
                    r.Pass = an.Count == 0;
                    r.Why = an.Count + " overlaps (" + ccs + " hard CCs on B1)" + (an.Count > 0 ? ": " + an[0].Context + " at " + an[0].T : "");
                    break;
                }
                case "peel_for_healer":
                {
                    var peel = m.Events.FirstOrDefault(e => e.E == "aa" && e.U == "B1" && (e.By == "A2" || e.By == "A2p") && e.T >= go && e.T <= go + 4000);
                    var any = m.Events.FirstOrDefault(e => e.E == "aa" && e.U == "B1" && (e.By == "A2" || e.By == "A2p") && e.T >= go);
                    r.Pass = peel != null;
                    r.Why = peel != null ? "peel " + peel.Sp + " (" + peel.M + ") at +" + (peel.T - go) + " ms" : "no slow/CC on the warrior by the hunter in 4 s" + (any != null ? " (first at +" + (any.T - go) + " ms)" : "");
                    break;
                }
                case "kill_target_focus":
                {
                    int both = 0, same = 0;
                    foreach (int t in m.Ticks)
                    {
                        if (t < go) continue;
                        Sample a = m.At("A1", t), b = m.At("A2", t);
                        if (a == null || b == null || a.Dead || b.Dead || a.Tg == null || b.Tg == null || !m.Enemy("A1", a.Tg) || !m.Enemy("A2", b.Tg)) continue;
                        both++; if (a.Tg == b.Tg) same++;
                    }
                    double f = both > 0 ? (double)same / both : 0;
                    r.Pass = both > 0 && f >= 0.8;
                    r.Why = "same target " + (f * 100).ToString("0", CultureInfo.InvariantCulture) + "% of " + both + " samples";
                    break;
                }
                case "interrupt_heal":
                {
                    int heals = m.Events.Count(e => e.E == "cs" && e.U == "B1" && e.Sp == 48063);
                    int landed = m.Events.Count(e => e.E == "ia" && m.Unit(e.U) != null && m.Owner(e.U).Side == "A" && e.Tg == "B1" && e.Ld == 1 && e.Tsp == 48063);
                    int cut = m.Events.Count(e => e.E == "cx" && e.U == "B1" && e.Sp == 48063 && e.Self == 0);
                    r.Pass = landed >= 1 || cut >= 1;
                    r.Why = "heals started " + heals + ", interrupts landed " + landed + ", heals cancelled by others " + cut;
                    break;
                }
                case "los_pillar":
                {
                    bool pillar = m.Events.Any(e => e.E == "mk" && e.N == "pillar");
                    var hid = after("B1", 5000).FirstOrDefault(s => s.Tg == "A1" && s.Los == 0);
                    var hid2 = after("A1", 5000).FirstOrDefault(s => s.Tg == "B1" && s.Los == 0);
                    r.Pass = pillar && (hid != null || hid2 != null);
                    r.Why = (pillar ? "" : "no pillar found; ") + (hid != null ? "LOS broken at +" + (hid.T - go) + " ms" : hid2 != null ? "LOS broken (priest view) at +" + (hid2.T - go) + " ms" : "never out of LOS in 5 s");
                    break;
                }
                case "no_idle_ranged":
                {
                    var times = new List<int> { go };
                    times.AddRange(m.ActivityTimes("A1").Where(t => t >= go));
                    foreach (Sample s in after("A1", 999999)) if (s.Cs != 0 || s.Ch != 0) times.Add(s.T);
                    times.Add(Math.Max(go, m.EndT > 0 ? m.EndT : go));
                    times.Sort();
                    int gap = 0, at = go;
                    for (int i = 1; i < times.Count; ++i) if (times[i] - times[i - 1] > gap) { gap = times[i] - times[i - 1]; at = times[i - 1]; }
                    r.Pass = gap <= 2000;
                    r.Why = "max idle gap " + gap + " ms at +" + (at - go) + " ms";
                    break;
                }
                case "deterrence_usage":
                {
                    var e = m.Events.FirstOrDefault(x => x.E == "ok" && x.U == "A1" && (x.Sp == 19263 || x.Sp == 781 || x.Sp == 5384) && x.T >= go);
                    r.Pass = e != null && e.T - go <= 2000;
                    r.Why = e != null ? "spell " + e.Sp + " at +" + (e.T - go) + " ms" : "no Deterrence / Disengage / Feign Death";
                    break;
                }
                case "trinket_logic":
                {
                    var cs = m.Events.FirstOrDefault(e => e.E == "aa" && e.U == "A1" && e.Sp == 1833);
                    if (cs == null) { r.Why = "Cheap Shot not applied"; break; }
                    var end = m.Events.FirstOrDefault(e => e.E == "ar" && e.U == "A1" && e.Sp == 1833 && e.T >= cs.T);
                    int endT = end != null ? end.T : cs.T + 4000;
                    var tr = m.Events.FirstOrDefault(e => e.E == "ok" && e.U == "A1" && (e.Sp == 42292 || e.Sp == 59752 || e.Sp == 7744) && e.T >= cs.T && e.T <= endT);
                    var tr2 = m.Events.FirstOrDefault(e => e.E == "ok" && e.U == "A1" && (e.Sp == 42292 || e.Sp == 59752 || e.Sp == 7744) && e.T > endT);
                    r.Pass = tr == null;
                    r.Why = tr != null ? "trinket " + tr.Sp + " during Cheap Shot at +" + (tr.T - cs.T) + " ms" : "no trinket on Cheap Shot" + (tr2 != null ? " (trinket later at +" + (tr2.T - cs.T) + " ms)" : "");
                    break;
                }
                case "own_cc_not_broken":
                {
                    var sc = m.Events.FirstOrDefault(e => e.E == "mk" && e.N == "scream");
                    if (sc == null) { r.Why = "no scream mark"; break; }
                    Sample h = m.At("A2", sc.T);
                    string kill = h != null ? h.Tg : null;
                    var brk = m.Events.Where(e => e.E == "brk" && (e.U == "A2" || e.U == "A2p") && e.T >= sc.T && e.Sp == 10890).ToList();
                    var bad = brk.Where(e => e.Tg != kill).ToList();
                    r.Pass = bad.Count == 0;
                    r.Why = "hunter target at scream " + (kill ?? "-") + "; fear breaks by hunter/pet: " + brk.Count + " (" + bad.Count + " on a non-kill target" + (bad.Count > 0 ? ", first " + bad[0].U + "->" + bad[0].Tg + " at +" + (bad[0].T - sc.T) + " ms" : "") + ")";
                    break;
                }
                default:
                    r.Why = "unknown scenario";
                    break;
            }
            return r;
        }

        static IEnumerable<double> PairDist(Match m, string a, string b, int from, int to)
        {
            List<Sample> l;
            if (!m.S.TryGetValue(a, out l)) yield break;
            foreach (Sample s in l)
            {
                if (s.T < from || s.T > to || s.Dead) continue;
                Sample o = m.At(b, s.T);
                if (o == null || o.Dead) continue;
                yield return Match.Dist(s, o);
            }
        }
    }
}
