using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;

namespace BepInEx.IOS;

/// <summary>
///     Native iOS platform primitives shared by the BepInEx loader chain.
///     All path discovery comes from libSystem, not from Doorstop environment variables.
/// </summary>
public static class IOSPlatform
{
    private static readonly bool s_isIOS =
        Directory.Exists("/System/Library/AccessibilityBundles");

    public static bool IsIOS => s_isIOS;

    [DllImport("libSystem.dylib", EntryPoint = "_NSGetExecutablePath",
        CallingConvention = CallingConvention.Cdecl)]
    private static extern int NSGetExecutablePath(byte[] buffer, ref uint size);

    [DllImport("libSystem.dylib", EntryPoint = "NSHomeDirectory",
        CallingConvention = CallingConvention.Cdecl)]
    private static extern IntPtr NSHomeDirectory();

    /// <summary>
    ///     Sandboxed container home directory (NSHomeDirectory).
    /// </summary>
    public static string HomeDirectory
    {
        get
        {
            IntPtr p = NSHomeDirectory();
            if (p != IntPtr.Zero)
            {
                string home = Marshal.PtrToStringAnsi(p);
                if (!string.IsNullOrEmpty(home)) return home;
            }
            return Environment.GetEnvironmentVariable("HOME") ?? "/var/mobile";
        }
    }

    public static string DocumentsPath => Path.Combine(HomeDirectory, "Documents");

    /// <summary>
    ///     Absolute path of the running .app bundle, from dyld's executable path.
    /// </summary>
    public static string GetAppBundlePath()
    {
        var buf = new byte[1024];
        uint size = (uint)buf.Length;
        if (NSGetExecutablePath(buf, ref size) != 0)
            return null;
        int nul = Array.IndexOf(buf, (byte)0);
        string exe = Encoding.UTF8.GetString(buf, 0, nul < 0 ? buf.Length : nul);
        int slash = exe.LastIndexOf('/');
        if (slash <= 0) return null;
        string dir = exe.Substring(0, slash);
        int app = dir.LastIndexOf(".app/", StringComparison.Ordinal);
        return app >= 0 ? exe.Substring(0, app + 4) : dir;
    }

    /// <summary>
    ///     Writable BepInEx root: &lt;container&gt;/Documents/iceinex.
    ///     The .app bundle itself is code-signed read-only.
    /// </summary>
    public static string BepInExRootPath => Path.Combine(DocumentsPath, "iceinex");

    /// <summary>
    ///     UnityFramework Mach-O location inside the app bundle.
    /// </summary>
    public static string FindUnityFramework(string appBundle)
    {
        if (string.IsNullOrEmpty(appBundle)) return null;
        string[] candidates =
        {
            Path.Combine(Path.Combine(Path.Combine(appBundle, "Frameworks"), "UnityFramework.framework"), "UnityFramework"),
            Path.Combine(Path.Combine(appBundle, "UnityFramework.framework"), "UnityFramework")
        };
        foreach (string path in candidates)
            if (File.Exists(path)) return path;

        string frameworks = Path.Combine(appBundle, "Frameworks");
        if (Directory.Exists(frameworks))
            foreach (string dir in Directory.GetDirectories(frameworks, "*.framework"))
            {
                string name = Path.GetFileName(dir).Replace(".framework", "");
                string candidate = Path.Combine(dir, name);
                if (File.Exists(candidate)) return candidate;
            }
        return null;
    }
}
