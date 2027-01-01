// [R302] 内置 AssetBundle 平台标记加载期转换器（IceInEx AssetBundle Platform Fix）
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
//   非 UnityFS / 非 platform=5 / 任何异常 → 原样透传，零副作用。
using System;
using System.Reflection;
using BepInEx;
using BepInEx.Unity.IL2CPP;
using BepInEx.Logging;
using HarmonyLib;
using Il2CppInterop.Runtime.InteropTypes.Arrays;

namespace IceInEx
{
    [BepInPlugin("com.iceinex.assetbundlefix", "IceInEx AssetBundle Platform Fix", "1.0.0")]
    public class AssetBundleFixPlugin : BasePlugin
    {
        internal static ManualLogSource L;

        public override void Load()
        {
            L = Log;
            UnityFSConverter.Log = LogMsg;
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
                        harmony.Patch(m, prefix: new HarmonyMethod(typeof(BundlePrefix), nameof(BundlePrefix.Prefix)));
                        count++;
                        LogMsg("[R302] patched " + m);
                    }
                }
                LogMsg("[R302] ready, patched=" + count);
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
        // 用 __args 按索引替换第一个参数，避免 Harmony ref 参数签名匹配差异。
        public static void Prefix(object[] __args)
        {
            try
            {
                if (__args == null || __args.Length < 1) return;
                var src = __args[0] as Il2CppStructArray<byte>;
                if (src == null) return;
                byte[] raw = src.AsSpan().ToArray();
                byte[] converted = UnityFSConverter.Convert(raw);
                if (converted != null)
                {
                    __args[0] = new Il2CppStructArray<byte>(converted);
                    AssetBundleFixPlugin.LogMsg("[R302] 输入已替换 " + raw.Length + " -> " + converted.Length + " bytes");
                }
            }
            catch (Exception e)
            {
                AssetBundleFixPlugin.LogMsg("[R302] prefix 异常，原样透传: " + e);
            }
        }
    }
}
