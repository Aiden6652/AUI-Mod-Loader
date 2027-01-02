// [R303] AssetBundle 转换结果磁盘缓存（加载提速 + 换模组自动失效）
//
// R302 首次启动要把 188MB 的 UnityFS(LZMA) 全量解压 + 改 platform + 重打包，
// 桌面实测 3.34s / 400MB 峰值内存，iOS 更慢。转换结果只取决于输入字节，
// 因此按「模组指纹 + 输入指纹」缓存到 Documents/BepInEx/cache/，
// 下次启动直接 File.ReadAllBytes 复制出来交给 Unity：
// 跳过 LZMA 解压、跳过重打包、也跳过 188MB 的 src.AsSpan().ToArray() 输入拷贝。
//
// 换模组自动失效：key 含 Documents/BepInEx/nebula/*.dll + NebulaLoader.dll 的
// 长度与首尾采样指纹；换模组后 key 变化，绝不读旧缓存，并清理旧缓存文件。
// 任何校验失败都静默回退到 R302 原转换链，绝不影响加载正确性。
using System;
using System.Collections.Generic;
using System.IO;
using Il2CppInterop.Runtime.InteropTypes.Arrays;

namespace IceInEx
{
    internal static class BundleCache
    {
        // [R322] R322 起转换结果含 Windows(D3D11)→iOS(Metal) 精确 shader 变体，
        // 缓存版本必须同步升级，否则设备持续命中 R315v2 的未转 shader 旧缓存，
        // iOS 报 "Desired shader compiler platform 14 is not available in shader blob"。
        private const string TAG = "R322v1";
        private const string PREFIX = "iceinex_ab_";
        private const int SAMPLE = 4096;
        private const long MAX_CACHE_BYTES = 1024L * 1024 * 1024;

        // 同进程内重复 LoadFromMemory 同一 bundle 时零磁盘 IO
        private static readonly Dictionary<string, byte[]> s_mem = new Dictionary<string, byte[]>();

        // 模组指纹：BepInEx/nebula/ 全部文件 + plugins/NebulaLoader.dll
        // 每个文件取「文件名 + 长度 + mtime + 全量 SHA256」，流式计算零大内存。
        // 换模组 / 更新模组（哪怕只改 1 字节或同名同大小覆盖）都必变 → 旧缓存绝不命中。
        // 不缓存指纹本身（nebula 目录只有几个文件，重算 <10ms），运行期覆盖也立刻失效。
        private static string ModFingerprint()
        {
            ulong h = 14695981039346656037UL;
            try
            {
                string root = BepInEx.Paths.BepInExRootPath;
                if (!string.IsNullOrEmpty(root))
                {
                    var files = new List<string>();
                    string nebDir = Path.Combine(root, "nebula");
                    if (Directory.Exists(nebDir))
                        files.AddRange(Directory.GetFiles(nebDir, "*", SearchOption.AllDirectories));
                    string loader = Path.Combine(root, "plugins", "NebulaLoader.dll");
                    if (File.Exists(loader)) files.Add(loader);
                    files.Sort(StringComparer.OrdinalIgnoreCase);
                    foreach (string f in files)
                        h = MixFile(h, f);
                }
            }
            catch (Exception e)
            {
                AssetBundleFixPlugin.LogMsg("[R303] 模组指纹异常（按输入指纹隔离）: " + e.Message);
            }
            string fp = h.ToString("x16");
            AssetBundleFixPlugin.LogMsg("[R303] 模组指纹=" + fp);
            return fp;
        }

        private static ulong MixFile(ulong h, string path)
        {
            string name = Path.GetFileName(path);
            foreach (char c in name) { h ^= c; h *= 1099511628211UL; }
            using (var fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite))
            {
                long len = fs.Length;
                long ticks = File.GetLastWriteTimeUtc(path).Ticks;
                h ^= (ulong)len * 1099511628211UL;
                h ^= (ulong)ticks * 1099511628211UL;
                byte[] digest;
                try
                {
                    using (var sha = System.Security.Cryptography.SHA256.Create())
                        digest = sha.ComputeHash(fs);
                }
                catch
                {
                    // 极老 Mono 无 SHA256 时回退全量 FNV-1a 流式扫描，同样逐字节敏感
                    fs.Position = 0;
                    byte[] buf = new byte[65536];
                    int n;
                    while ((n = fs.Read(buf, 0, buf.Length)) > 0)
                        for (int i = 0; i < n; i++) { h ^= buf[i]; h *= 1099511628211UL; }
                    return h;
                }
                foreach (byte b in digest) { h ^= b; h *= 1099511628211UL; }
            }
            return h;
        }

        private static ulong HashSpan(Il2CppStructArray<byte> src)
        {
            int len = src.Length;
            ulong h = 14695981039346656037UL;
            int head = Math.Min(SAMPLE, len);
            for (int i = 0; i < head; i++) { h ^= src[i]; h *= 1099511628211UL; }
            int tail = Math.Max(head, len - SAMPLE);
            for (int i = tail; i < len; i++) { h ^= src[i]; h *= 1099511628211UL; }
            return h;
        }

        // key = 版本 + 模组指纹 + 输入长度 + 输入首尾指纹
        public static string KeyOf(Il2CppStructArray<byte> src)
        {
            return TAG + "_m" + ModFingerprint() + "_" +
                   src.Length.ToString() + "_" + HashSpan(src).ToString("x16");
        }

        private static string CacheDir()
        {
            string dir = BepInEx.Paths.CachePath;
            if (string.IsNullOrEmpty(dir))
                dir = Path.Combine(BepInEx.Paths.BepInExRootPath, "cache");
            return dir;
        }

        private static string PathFor(string key)
        {
            return Path.Combine(CacheDir(), PREFIX + key + ".unity3d");
        }

        // 命中返回已转换好的 UnityFS 字节；未命中或任何异常返回 null
        public static byte[] TryLoad(string key)
        {
            try
            {
                byte[] hit;
                if (s_mem.TryGetValue(key, out hit)) return hit;

                string p = PathFor(key);
                if (!File.Exists(p)) return null;
                long sz = new FileInfo(p).Length;
                if (sz <= 65536 || sz > MAX_CACHE_BYTES) return null;

                byte[] d = File.ReadAllBytes(p);
                if (!(d[0] == 'U' && d[1] == 'n' && d[2] == 'i' && d[3] == 't' &&
                      d[4] == 'y' && d[5] == 'F' && d[6] == 'S' && d[7] == 0)) return null;
                // UnityFS 头 declaredSize 必须与实际文件长度一致，防半截/损坏缓存
                long declared = ((long)(uint)((d[30] << 24) | (d[31] << 16) | (d[32] << 8) | d[33]) << 32)
                              | (uint)((d[34] << 24) | (d[35] << 16) | (d[36] << 8) | d[37]);
                if (declared != d.Length) return null;

                if (s_mem.Count >= 4) s_mem.Clear();
                s_mem[key] = d;
                return d;
            }
            catch (Exception e)
            {
                AssetBundleFixPlugin.LogMsg("[R303] 读缓存失败（回退转换）: " + e.Message);
                return null;
            }
        }

        // 写盘失败完全无害：下次启动重新转换即可
        public static void Save(string key, byte[] data)
        {
            try
            {
                if (s_mem.Count >= 4) s_mem.Clear();
                s_mem[key] = data;

                string dir = CacheDir();
                if (!string.IsNullOrEmpty(dir) && !Directory.Exists(dir)) Directory.CreateDirectory(dir);
                string p = PathFor(key);
                string tmp = p + ".tmp";
                File.WriteAllBytes(tmp, data);
                if (File.Exists(p)) File.Delete(p);
                File.Move(tmp, p);
                AssetBundleFixPlugin.LogMsg("[R303] 已写缓存 " + p + " (" + data.Length + " bytes)");
                PurgeOld(dir, p);
            }
            catch (Exception e)
            {
                AssetBundleFixPlugin.LogMsg("[R303] 写缓存跳过（不影响加载）: " + e.Message);
            }
        }

        // 换模组后清掉旧缓存，避免每换一版堆积 188MB
        private static void PurgeOld(string dir, string keep)
        {
            try
            {
                foreach (string f in Directory.GetFiles(dir, PREFIX + "*.unity3d*"))
                {
                    if (string.Equals(f, keep, StringComparison.OrdinalIgnoreCase)) continue;
                    File.Delete(f);
                    AssetBundleFixPlugin.LogMsg("[R303] 清理过期缓存 " + Path.GetFileName(f));
                }
            }
            catch { }
        }
    }
}
