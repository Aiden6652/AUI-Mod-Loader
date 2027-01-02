// [R322] 24 个 shader / 72 个精确 HLSLcc Metal MSL（gzip 内嵌，跨模组按名匹配）
using System; using System.Collections.Generic; using System.IO; using System.IO.Compression; using System.Text;
namespace IceInEx {
  public static class ShaderMslData {
    private const string B64 =
      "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";

    private static Dictionary<string, byte[]> _map;
    public static Dictionary<string, byte[]> Map {
      get {
        if (_map != null) return _map;
        var map = new Dictionary<string, byte[]>(StringComparer.Ordinal);
        byte[] gz = Convert.FromBase64String(B64);
        byte[] raw;
        using (var ms = new MemoryStream(gz))
        using (var gs = new GZipStream(ms, CompressionMode.Decompress))
        using (var outMs = new MemoryStream()) { gs.CopyTo(outMs); raw = outMs.ToArray(); }
        int p = 0;
        int count = BitConverter.ToInt32(raw, p); p += 4;
        for (int i = 0; i < count; i++) {
          int nl = BitConverter.ToInt32(raw, p); p += 4;
          string key = Encoding.ASCII.GetString(raw, p, nl); p += nl;
          int sub = BitConverter.ToInt32(raw, p); p += 4;
          int ml = BitConverter.ToInt32(raw, p); p += 4;
          byte[] msl = new byte[ml]; Buffer.BlockCopy(raw, p, msl, 0, ml); p += ml;
          map[key] = msl;
        }
        _map = map;
        return map;
      }
    }
    public static byte[] Get(string shaderName, int subIndex) {
      byte[] v;
      string safe = System.Text.RegularExpressions.Regex.Replace(shaderName, @"[^A-Za-z0-9_]+", "_").Trim('_');
      return Map.TryGetValue(safe + "_sub" + subIndex, out v) ? v : null;
    }
  }
}
