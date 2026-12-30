using System;
using System.IO;
using System.Runtime.InteropServices;
using BepInEx.IOS;
using BepInEx.Preloader.Core;

namespace BepInEx.Unity.IL2CPP;

/// <summary>
///     Native iOS doorstop entrypoint invoked by the embedded MonoVM host.
///     All iOS path mapping is implemented in managed source via libSystem;
///     no Doorstop environment variables are used anywhere in the chain.
/// </summary>
public static class IOSDoorstop
{
    private const int RTLD_NOW = 0x2;

    [DllImport("libSystem.dylib", EntryPoint = "dlopen",
        CallingConvention = CallingConvention.Cdecl, CharSet = CharSet.Ansi)]
    private static extern IntPtr dlopen(string path, int mode);

    [DllImport("libSystem.dylib", EntryPoint = "dlsym",
        CallingConvention = CallingConvention.Cdecl, CharSet = CharSet.Ansi)]
    private static extern IntPtr dlsym(IntPtr handle, string symbol);

    public static void Start()
    {
        var appBundle = IOSPlatform.GetAppBundlePath();
        if (string.IsNullOrEmpty(appBundle))
            throw new InvalidOperationException("iOS: cannot locate the app bundle");

        var unityFramework = FindUnityFramework(appBundle);
        if (string.IsNullOrEmpty(unityFramework))
            throw new InvalidOperationException("iOS: UnityFramework not found in " + appBundle);

        var bepinRoot = IOSPlatform.BepInExRootPath;
        var coreDir = Path.Combine(bepinRoot, "core");

        Directory.CreateDirectory(coreDir);
        Directory.CreateDirectory(Path.Combine(bepinRoot, "plugins"));
        Directory.CreateDirectory(Path.Combine(bepinRoot, "patchers"));
        Directory.CreateDirectory(Path.Combine(bepinRoot, "interop"));
        Directory.CreateDirectory(Path.Combine(bepinRoot, "config"));
        Directory.CreateDirectory(Path.Combine(bepinRoot, "cache"));

        EnvVars.SetIOS(appBundle, unityFramework, coreDir);
        IOSNative.RegisterUnityFramework(unityFramework);

        UnityPreloaderRunner.PreloaderMain();
    }

    private static string FindUnityFramework(string appBundle)
    {
        string candidate = IOSPlatform.FindUnityFramework(appBundle);
        if (candidate == null)
            return null;
        IntPtr h = dlopen(candidate, RTLD_NOW);
        return h != IntPtr.Zero && dlsym(h, "il2cpp_init") != IntPtr.Zero ? candidate : null;
    }
}
