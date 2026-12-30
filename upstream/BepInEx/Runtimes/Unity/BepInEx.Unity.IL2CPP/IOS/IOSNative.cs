using System;
using System.IO;
using System.Runtime.InteropServices;

namespace BepInEx.Unity.IL2CPP;

/// <summary>
///     iOS native runtime primitives: UnityFramework loading and code-page helpers.
/// </summary>
internal static class IOSNative
{
    internal static readonly bool IsIOS = BepInEx.IOS.IOSPlatform.IsIOS;

    private static string s_unityFrameworkPath;

    internal static string UnityFrameworkPath => s_unityFrameworkPath;

    internal static void RegisterUnityFramework(string path)
    {
        s_unityFrameworkPath = path;
    }

    /// <summary>
    ///     iOS has no GameAssembly.dll; the IL2CPP runtime is exported by UnityFramework.
    /// </summary>
    internal static IntPtr LoadUnityFramework()
    {
        if (string.IsNullOrEmpty(s_unityFrameworkPath) || !File.Exists(s_unityFrameworkPath))
            return IntPtr.Zero;
        return NativeLibrary.Load(s_unityFrameworkPath);
    }

    /// <summary>
    ///     Locate global-metadata.dat across Unity versions and iOS bundle layouts.
    ///     Unity may place it under Data/Managed/Metadata, Data/il2cpp_data/Metadata,
    ///     inside UnityFramework.framework, or at the app bundle root.
    /// </summary>
    internal static string FindGlobalMetadata()
    {
        var bundle = BepInEx.IOS.IOSPlatform.GetAppBundlePath();
        if (string.IsNullOrEmpty(bundle)) return null;

        string framework = Path.Combine(Path.Combine(bundle, "Frameworks"), "UnityFramework.framework");
        string[] roots =
        {
            bundle,
            Path.Combine(bundle, "Data"),
            framework,
            Path.Combine(framework, "Data")
        };
        string[] relatives =
        {
            "Data/Managed/Metadata/global-metadata.dat",
            "Data/il2cpp_data/Metadata/global-metadata.dat",
            "Managed/Metadata/global-metadata.dat",
            "il2cpp_data/Metadata/global-metadata.dat",
            "Metadata/global-metadata.dat",
            "global-metadata.dat"
        };
        foreach (var root in roots)
            foreach (var rel in relatives)
            {
                var candidate = Path.Combine(root, rel.Replace('/', Path.DirectorySeparatorChar));
                if (File.Exists(candidate)) return candidate;
            }

        try
        {
            foreach (var found in Directory.EnumerateFiles(bundle, "global-metadata.dat",
                                                           SearchOption.AllDirectories))
                return found;
        }
        catch (Exception)
        {
            // Sandboxed bundle may deny enumeration of some directories.
        }
        return null;
    }
}
