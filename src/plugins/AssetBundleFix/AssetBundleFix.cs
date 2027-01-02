// [R302] 内置 AssetBundle 平台标记加载期转换器（IceInEx AssetBundle Platform Fix）
// [R303] 加转换结果磁盘/内存缓存，热启动跳过 LZMA 全量解压与重打包
// [R304] 真机 R302 转换正确但仍报 Build target=5：__args[0] 写回未传到 IL2Cpp 原生加载链；
//        改为 Prefix 短路 + 强类型委托直调 LoadFromMemory_Internal，新数组作为真实实参传入
// [R322] 24 个 Windows(D3D11) 模组自定义 shader 精确移植 iOS(Metal)：
//        按 shader 名 + subprogram 索引查内嵌 HLSLcc MSL 表，逐条重建 202012090
//        Metal ShaderSubProgram（0xF00DCAFE + 明文 MSL + channels/type/platform），
//        并同步改 SerializedPass.m_Platforms 与对象表/8 字节对齐布局，跨模组自动生效。
// [R306] 真机 R305：AssetBundle 平台转换已真通（188096527 bytes 加载成功），但 iOS
//        UnityFramework 的 icall 表被裁剪，同步 LoadAsset_Internal /
//        LoadAssetWithSubAssets_Internal 根本不存在，只有异步版本与 GetResult/allAssets；
//        Prefix 短路这两个缺失的同步 icall，改走异步原生 icall + 同步取结果。
//
// 背景（R301 真机）：
//   R301 恢复 UnityEngine.Object cctor 后加载器链已通、NOS 加载动画已播，
//   但 NebulaAsset.Preprocess 调 AssetBundle.LoadFromMemory(Il2CppStructArray<byte>)
//   被 Unity iOS 拒绝：
//     "The file can not be loaded because it was created for another build target
//      that is not compatible with this platform. File's Build target is: 5"
//   5 = StandaloneWindows，iOS = 9；模组包从 PC 摘出，内嵌 UnityFS 的
//   SerializedFile 头里 m_TargetPlatform = 5。
//
// 做法（零改 UnityFramework、零改 AOT 链、零跳过、与 PC 语义一致）：
//   在 BepInEx 插件层用 HarmonyX Prefix 拦 AssetBundle.LoadFromMemory /
//   LoadFromMemory_Internal，若 UnityFS 内 SerializedFile platform 为 Windows(5)，
//   加载期转换字节流（详见 UnityFSConverter.cs），再交给原方法继续原加载链。
//   R303：按输入首尾指纹缓存转换结果到 BepInEx/cache/，命中直接读盘，
//         连 188MB 的 src.AsSpan().ToArray() 输入拷贝都省掉。
//   非 UnityFS / 非 platform=5 / 任何异常 → 原样透传，零副作用。
using System;
using System.Diagnostics;
using System.Reflection;
using BepInEx;
using BepInEx.Unity.IL2CPP;
using BepInEx.Logging;
using HarmonyLib;
using Il2CppInterop.Runtime.InteropTypes.Arrays;

namespace IceInEx
{
    [BepInPlugin("com.iceinex.assetbundlefix", "IceInEx AssetBundle Platform Fix", "1.4.0")]
    public class AssetBundleFixPlugin : BasePlugin
    {
        internal static ManualLogSource L;

        // R304：绑定未走 Harmony __args 写回的原始内部加载函数，新数组作为委托实参直传
        internal delegate object LoadInternalDelegate(Il2CppStructArray<byte> bytes, uint crc);
        internal static LoadInternalDelegate DirectLoadInternal;

        // R306/R307：iOS icall 表只有异步版本，绑定异步原生 icall + 同步取结果。
        // 真机 interop 的 type 参数是 Il2CppSystem.Type（非 System.Type），R307 修正。
        internal delegate UnityEngine.AssetBundleRequest LoadAssetAsyncDelegate(
            UnityEngine.AssetBundle bundle, string name, Il2CppSystem.Type type);
        internal delegate object GetAssetDelegate(UnityEngine.AssetBundleRequest req);
        internal delegate UnityEngine.AssetBundleRequest LoadSubAssetsAsyncDelegate(
            UnityEngine.AssetBundle bundle, string name, Il2CppSystem.Type type);
        internal delegate object GetAllAssetsDelegate(UnityEngine.AssetBundleRequest req);
        internal static LoadAssetAsyncDelegate DirectLoadAssetAsync;
        internal static GetAssetDelegate DirectGetAsset;
        internal static LoadSubAssetsAsyncDelegate DirectLoadSubAssetsAsync;
        internal static GetAllAssetsDelegate DirectGetAllAssets;

        public override void Load()
        {
            L = Log;
            UnityFSConverter.Log = LogMsg;
            UnityFSShaderConverter.Log = LogMsg;
            try
            {
                var harmony = new Harmony("com.iceinex.assetbundlefix");
                Type ab = AccessTools.TypeByName("UnityEngine.AssetBundle, UnityEngine.AssetBundleModule");
                if (ab == null) ab = AccessTools.TypeByName("UnityEngine.AssetBundle");
                if (ab == null)
                {
                    LogMsg("[R302] ✗ 找不到 UnityEngine.AssetBundle，插件空转");
                    return;
                }
                Type arrType = typeof(Il2CppStructArray<byte>);
                int count = 0;
                foreach (string name in new[] { "LoadFromMemory", "LoadFromMemory_Internal" })
                {
                    foreach (MethodInfo m in ab.GetMethods(BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Static))
                    {
                        if (m.Name != name) continue;
                        ParameterInfo[] ps = m.GetParameters();
                        if (ps.Length < 1 || ps[0].ParameterType != arrType) continue;
                        if (name == "LoadFromMemory_Internal" && ps.Length == 2 && ps[1].ParameterType == typeof(uint)
                            && DirectLoadInternal == null)
                        {
                            try
                            {
                                DirectLoadInternal = (LoadInternalDelegate)Delegate.CreateDelegate(
                                    typeof(LoadInternalDelegate), m);
                                LogMsg("[R304] 直调委托已绑定 " + m);
                            }
                            catch (Exception e)
                            {
                                LogMsg("[R304] 直调委托绑定失败（回退 __args）: " + e.Message);
                            }
                        }
                        harmony.Patch(m, prefix: new HarmonyMethod(typeof(BundlePrefix), nameof(BundlePrefix.Prefix)));
                        count++;
                        LogMsg("[R302] patched " + m);
                    }
                }
                // [R306] iOS UnityFramework 裁剪了同步 LoadAsset_Internal /
                // LoadAssetWithSubAssets_Internal，但异步版本与 GetResult/allAssets icall 存在。
                int icallFixes = 0;
                foreach (MethodInfo m in ab.GetMethods(BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Static | BindingFlags.Instance))
                {
                    ParameterInfo[] ps = m.GetParameters();
                    if (ps.Length != 2 || ps[0].ParameterType != typeof(string)) continue;
                    if (ps[1].ParameterType != typeof(Il2CppSystem.Type) && ps[1].ParameterType != typeof(Type)) continue;
                    if (m.Name == "LoadAssetAsync_Internal" && DirectLoadAssetAsync == null)
                    {
                        try
                        {
                            DirectLoadAssetAsync = (LoadAssetAsyncDelegate)Delegate.CreateDelegate(
                                typeof(LoadAssetAsyncDelegate), m);
                            LogMsg("[R306] 已绑定异步 icall " + m);
                        }
                        catch (Exception e) { LogMsg("[R306] 绑定 LoadAssetAsync_Internal 失败: " + e.Message); }
                    }
                    else if (m.Name == "LoadAssetWithSubAssetsAsync_Internal" && DirectLoadSubAssetsAsync == null)
                    {
                        try
                        {
                            DirectLoadSubAssetsAsync = (LoadSubAssetsAsyncDelegate)Delegate.CreateDelegate(
                                typeof(LoadSubAssetsAsyncDelegate), m);
                            LogMsg("[R306] 已绑定异步 icall " + m);
                        }
                        catch (Exception e) { LogMsg("[R306] 绑定 LoadAssetWithSubAssetsAsync_Internal 失败: " + e.Message); }
                    }
                    else if (m.Name == "LoadAsset_Internal")
                    {
                        harmony.Patch(m, prefix: new HarmonyMethod(typeof(BundlePrefix), nameof(BundlePrefix.LoadAssetPrefix)));
                        icallFixes++;
                        LogMsg("[R306] patched 缺失同步 icall " + m);
                    }
                    else if (m.Name == "LoadAssetWithSubAssets_Internal")
                    {
                        harmony.Patch(m, prefix: new HarmonyMethod(typeof(BundlePrefix), nameof(BundlePrefix.LoadSubAssetsPrefix)));
                        icallFixes++;
                        LogMsg("[R306] patched 缺失同步 icall " + m);
                    }
                }
                Type reqType = typeof(UnityEngine.AssetBundleRequest);
                {
                    PropertyInfo assetProp = reqType.GetProperty("asset", BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic);
                    if (assetProp != null)
                    {
                        try
                        {
                            DirectGetAsset = (GetAssetDelegate)Delegate.CreateDelegate(typeof(GetAssetDelegate), assetProp.GetGetMethod(true));
                            LogMsg("[R306] 已绑定 AssetBundleRequest.get_asset");
                        }
                        catch (Exception e) { LogMsg("[R306] 绑定 get_asset 失败: " + e.Message); }
                    }
                    PropertyInfo allProp = reqType.GetProperty("allAssets", BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic);
                    if (allProp != null)
                    {
                        try
                        {
                            DirectGetAllAssets = (GetAllAssetsDelegate)Delegate.CreateDelegate(typeof(GetAllAssetsDelegate), allProp.GetGetMethod(true));
                            LogMsg("[R306] 已绑定 AssetBundleRequest.get_allAssets");
                        }
                        catch (Exception e) { LogMsg("[R306] 绑定 get_allAssets 失败: " + e.Message); }
                    }
                }
                LogMsg("[R302/R303/R304/R306/R307] ready, patched=" + count +
                    ", direct=" + (DirectLoadInternal != null) +
                    ", icallFixes=" + icallFixes +
                    ", async=" + (DirectLoadAssetAsync != null && DirectGetAsset != null) +
                    ", cache=" + (Paths.CachePath ?? "(null)"));
                if (icallFixes == 0 || DirectLoadAssetAsync == null)
                {
                    foreach (MethodInfo m in ab.GetMethods(BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Static | BindingFlags.Instance))
                    {
                        if (!m.Name.Contains("LoadAsset")) continue;
                        LogMsg("[R307] 签名 " + m.Name + "(" +
                            string.Join(",", Array.ConvertAll(m.GetParameters(), p => p.ParameterType.FullName)) + ")");
                    }
                }
            }
            catch (Exception e)
            {
                LogMsg("[R302] init FAILED（保持原加载链）: " + e);
            }
        }

        internal static void LogMsg(string s)
        {
            if (L != null) L.LogInfo(s);
        }
    }

    public static class BundlePrefix
    {
        // R304：直调内部加载函数期间置位，避免内层 LoadFromMemory_Internal 的 Prefix 重复转换/递归
        [ThreadStatic]
        internal static bool Bypass;

        // R304：短路 Prefix。真机 R302 证明仅改 __args[0] 无法把新数组传进
        // Il2CppInterop 生成的 AssetBundle.LoadFromMemory* 原生调用（Unity 仍读到 platform=5）。
        // 这里直接把新数组作为强类型委托实参调用原生加载链，再由 __result 返回给调用方。
        public static bool Prefix(object[] __args, ref object __result)
        {
            if (Bypass) return true;
            try
            {
                if (__args == null || __args.Length < 1) return true;
                var src = __args[0] as Il2CppStructArray<byte>;
                if (src == null || src.Length < 80) return true;

                // [R303] 先查缓存：只读首尾各 4KiB 算指纹，不复制 188MB 输入
                string key = BundleCache.KeyOf(src);
                byte[] result = BundleCache.TryLoad(key);
                var sw = Stopwatch.StartNew();
                if (result != null)
                {
                    AssetBundleFixPlugin.LogMsg("[R303] 缓存命中 " + key + "，" +
                        result.Length + " bytes，" + sw.ElapsedMilliseconds + "ms（跳过 LZMA 解压）");
                }
                else
                {
                    // 未命中：走 R302 原转换链，结果落盘供下次启动命中
                    byte[] raw = src.AsSpan().ToArray();
                    result = UnityFSConverter.Convert(raw);
                    if (result != null)
                    {
                        BundleCache.Save(key, result);
                        AssetBundleFixPlugin.LogMsg("[R303] 冷启动转换 " + sw.ElapsedMilliseconds +
                            "ms（含写缓存），" + raw.Length + " -> " + result.Length + " bytes");
                    }
                }

                if (result != null)
                {
                    uint crc = __args.Length > 1 && __args[1] is uint u ? u : 0u;
                    var replacement = new Il2CppStructArray<byte>(result);
                    __args[0] = replacement;
                    var direct = AssetBundleFixPlugin.DirectLoadInternal;
                    if (direct != null)
                    {
                        Bypass = true;
                        try
                        {
                            __result = direct(replacement, crc);
                        }
                        finally
                        {
                            Bypass = false;
                        }
                        AssetBundleFixPlugin.LogMsg("[R304] 短路直调 LoadFromMemory_Internal，" +
                            "实参=" + replacement.Length + " bytes, crc=" + crc +
                            ", result=" + (__result == null ? "null" : __result.GetType().Name));
                        return false;
                    }
                    AssetBundleFixPlugin.LogMsg("[R304] 无直调委托，保留 __args[0] 替换");
                }
            }
            catch (Exception e)
            {
                AssetBundleFixPlugin.LogMsg("[R302/R303/R304] prefix 异常，原样透传: " + e);
            }
            return true;
        }

        // [R306/R307] iOS icall 表缺少同步 LoadAsset_Internal；
        // 走真实存在的 LoadAssetAsync_Internal + AssetBundleRequest.get_asset（GetResult icall）同步取结果。
        public static bool LoadAssetPrefix(UnityEngine.AssetBundle __instance, string name, Il2CppSystem.Type type, ref object __result)
        {
            var asyncLoad = AssetBundleFixPlugin.DirectLoadAssetAsync;
            var getter = AssetBundleFixPlugin.DirectGetAsset;
            if (__instance == null || asyncLoad == null || getter == null) return true;
            try
            {
                var req = asyncLoad(__instance, name, type);
                object asset = req != null ? getter(req) : null;
                __result = asset;
                AssetBundleFixPlugin.LogMsg("[R307] LoadAsset_Internal → 异步 icall 同步取结果: " +
                    name + " -> " + (asset == null ? "null" : asset.GetType().Name));
                return false;
            }
            catch (Exception e)
            {
                AssetBundleFixPlugin.LogMsg("[R307] LoadAssetPrefix 异常，原样透传: " + e);
                return true;
            }
        }

        // [R306/R307] 同理补同步 LoadAssetWithSubAssets_Internal（iOS 只有 Async 版本）
        public static bool LoadSubAssetsPrefix(UnityEngine.AssetBundle __instance, string name, Il2CppSystem.Type type, ref object __result)
        {
            var asyncLoad = AssetBundleFixPlugin.DirectLoadSubAssetsAsync;
            var getter = AssetBundleFixPlugin.DirectGetAllAssets;
            if (__instance == null || asyncLoad == null || getter == null) return true;
            try
            {
                var req = asyncLoad(__instance, name, type);
                object assets = req != null ? getter(req) : null;
                __result = assets;
                AssetBundleFixPlugin.LogMsg("[R307] LoadAssetWithSubAssets_Internal → 异步 icall 同步取结果: " +
                    name + " -> " + (assets == null ? "null" : assets.GetType().Name));
                return false;
            }
            catch (Exception e)
            {
                AssetBundleFixPlugin.LogMsg("[R307] LoadSubAssetsPrefix 异常，原样透传: " + e);
                return true;
            }
        }
    }
}
