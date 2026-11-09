# Hunter mobility metrics from fight-recorder replays (Stage 1, owner's "always mobile" hunter model):
#   - share of alive time within 8 yd of an alive enemy melee
#   - share of alive time moving
#   - damage per minute while moving / while standing (needs the "dd" sample field, recorder >= v70)
# Usage: powershell -File E:\WoW\scripts\hunter_mobility.ps1 -Filter 'arena_20261109_12*' [-Since '...'] [-Dir ...] [-Spec hunter:1]
param([string]$Dir = 'E:\WoW\Server\AC-bench\logs\replays', [string]$Filter = 'arena_*', [string]$Since = '', [string]$Spec = 'hunter:1')
$src = @"
using System; using System.IO; using System.Collections.Generic; using System.Text.RegularExpressions; using System.Globalization;
public static class HM {
  static Regex rU = new Regex("\"u\":\"([^\"]+)\""), rT = new Regex("\"t\":(\\d+)"), rX = new Regex("\"x\":(-?[0-9.]+)"), rY = new Regex("\"y\":(-?[0-9.]+)"),
    rHp = new Regex("\"hp\":(\\d+)"), rDd = new Regex("\"(?:dd|dmg)\":(\\d+)"), rMv = new Regex("\"mv\":\""),
    rUnit = new Regex("\\{[^{}]*\"id\":\"([AB]\\d)\"[^{}]*\"spec\":\"([a-z]+:\\d)\"[^{}]*\\}|\\{[^{}]*\"spec\":\"([a-z]+:\\d)\"[^{}]*\"id\":\"([AB]\\d)\"[^{}]*\\}");
  static double D(string s) { return double.Parse(s, CultureInfo.InvariantCulture); }
  static bool Melee(string sp) { return sp.StartsWith("warrior") || sp.StartsWith("rogue") || sp.StartsWith("dk") || sp == "paladin:2" || sp == "shaman:1" || sp == "druid:1"; }
  public static double[] Run(string[] files, string spec) {
    double alive = 0, near = 0, moving = 0, dmgMove = 0, dmgStand = 0, tMove = 0, tStand = 0; int matches = 0, withDd = 0;
    foreach (var f in files) {
      var lines = File.ReadAllLines(f); if (lines.Length < 2) continue;
      var specOf = new Dictionary<string,string>();
      foreach (Match m in rUnit.Matches(lines[0])) { string id = m.Groups[1].Success ? m.Groups[1].Value : m.Groups[4].Value; string sp = m.Groups[2].Success ? m.Groups[2].Value : m.Groups[3].Value; specOf[id] = sp; }
      var hunters = new List<string>(); foreach (var kv in specOf) if (kv.Value == spec) hunters.Add(kv.Key);
      if (hunters.Count == 0) continue; matches++;
      // last sample per unit per time slot
      var pos = new Dictionary<string,double[]>(); var lastT = new Dictionary<string,int>(); var lastDd = new Dictionary<string,long>(); bool any = false;
      foreach (var l in lines) {
        if (l.Contains("\"e\":") || !l.Contains("\"x\":")) continue;
        var mu = rU.Match(l); if (!mu.Success) continue; string u = mu.Groups[1].Value;
        int t = int.Parse(rT.Match(l).Groups[1].Value); var mh = rHp.Match(l); int hp = mh.Success ? int.Parse(mh.Groups[1].Value) : 0;
        pos[u] = new double[] { D(rX.Match(l).Groups[1].Value), D(rY.Match(l).Groups[1].Value), hp, t };
        if (!hunters.Contains(u)) continue;
        var md = rDd.Match(l); long dd = md.Success ? long.Parse(md.Groups[1].Value) : 0; if (md.Success) any = true;
        int pt; if (!lastT.TryGetValue(u, out pt)) { lastT[u] = t; lastDd[u] = dd; continue; }
        double dt = (t - pt) / 1000.0; lastT[u] = t; long ddd = dd - lastDd[u]; lastDd[u] = dd;
        if (hp <= 0 || dt <= 0 || dt > 1.0) continue;
        bool mv = rMv.IsMatch(l); alive += dt; if (mv) { moving += dt; tMove += dt; dmgMove += ddd; } else { tStand += dt; dmgStand += ddd; }
        char side = u[0]; double[] me = pos[u];
        foreach (var kv in pos) {
          if (kv.Key.Length != 2 || kv.Key[0] == side) continue; string sp; if (!specOf.TryGetValue(kv.Key, out sp) || !Melee(sp)) continue;
          if (kv.Value[2] <= 0 || t - kv.Value[3] > 400) continue;
          double dx = kv.Value[0] - me[0], dy = kv.Value[1] - me[1]; if (dx*dx + dy*dy <= 64) { near += dt; break; }
        }
      }
      if (any) withDd++;
    }
    return new double[] { matches, alive / 60.0, alive > 0 ? near / alive : 0, alive > 0 ? moving / alive : 0, tMove > 0 ? dmgMove / (tMove / 60.0) : 0, tStand > 0 ? dmgStand / (tStand / 60.0) : 0, withDd };
  }
}
"@
if (-not ('HM' -as [type])) { Add-Type -TypeDefinition $src }
$files = Get-ChildItem -Path $Dir -Filter ($Filter + '.jsonl') | Where-Object { -not $Since -or $_.LastWriteTime -ge [datetime]$Since } | ForEach-Object { $_.FullName }
$r = [HM]::Run([string[]]$files, $Spec)
"{0}: matches {1}, alive {2:N1} min, within 8 yd of enemy melee {3:P1}, moving {4:P1}, dmg/min moving {5:N0}, dmg/min standing {6:N0} (matches with dd: {7})" -f $Spec, $r[0], $r[1], $r[2], $r[3], $r[4], $r[5], $r[6]
