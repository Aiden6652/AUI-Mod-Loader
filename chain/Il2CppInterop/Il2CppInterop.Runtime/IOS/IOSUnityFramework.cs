using System;
using System.IO;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;

namespace Il2CppInterop.Runtime.IOS;

/// <summary>
///     Source-level iOS binding for IL2CPP's native runtime.
///     Unity on iOS exports the il2cpp_* ABI from UnityFramework.framework/UnityFramework
///     instead of GameAssembly.dll. Every [DllImport("GameAssembly")] in IL2CPP.cs is
///     resolved to that Mach-O image by the module initializer below, so PC interop
///     assemblies and plugins need no changes whatsoever.
/// </summary>
public static class IOSUnityFramework
{
    private const int RTLD_NOW = 0x2;
    private const int RTLD_NOLOAD = 0x4;
    private static readonly object s_lock = new object();
    private static IntPtr s_handle = IntPtr.Zero;
    private static string s_path;
    private static bool s_resolved;

    internal static readonly bool IsIOS =
        Directory.Exists("/System/Library/AccessibilityBundles");

    [DllImport("libSystem.dylib", EntryPoint = "_NSGetExecutablePath",
        CallingConvention = CallingConvention.Cdecl)]
    private static extern int NSGetExecutablePath(byte[] buffer, ref uint size);

    [DllImport("libSystem.dylib", EntryPoint = "dlopen",
        CallingConvention = CallingConvention.Cdecl, CharSet = CharSet.Ansi)]
    private static extern IntPtr dlopen(string path, int mode);

    [DllImport("libSystem.dylib", EntryPoint = "dlsym",
        CallingConvention = CallingConvention.Cdecl, CharSet = CharSet.Ansi)]
    private static extern IntPtr dlsym(IntPtr handle, string symbol);

    [DllImport("libSystem.dylib", EntryPoint = "_dyld_image_count",
        CallingConvention = CallingConvention.Cdecl)]
    private static extern uint DyldImageCount();

    [DllImport("libSystem.dylib", EntryPoint = "_dyld_get_image_name",
        CallingConvention = CallingConvention.Cdecl)]
    private static extern IntPtr DyldGetImageName(uint index);

    [DllImport("libSystem.dylib", EntryPoint = "_dyld_get_image_header",
        CallingConvention = CallingConvention.Cdecl)]
    private static extern IntPtr DyldGetImageHeader(uint index);

    [DllImport("libSystem.dylib", EntryPoint = "_dyld_get_image_vmaddr_slide",
        CallingConvention = CallingConvention.Cdecl)]
    private static extern IntPtr DyldGetImageVmaddrSlide(uint index);

    /// <summary>
    ///     Locate the loaded UnityFramework Mach-O image and its __TEXT segment range.
    ///     Replaces Process.GetCurrentProcess().Modules, which .NET 8 Mono on iOS does
    ///     not implement and which in any case filters for "GameAssembly.dll".
    /// </summary>
    public static bool TryGetImageInfo(out string name, out nint baseAddress, out int size)
    {
        name = null;
        baseAddress = 0;
        size = 0;
        if (!IsIOS)
            return false;

        uint count = DyldImageCount();
        for (uint i = 0; i < count; i++)
        {
            IntPtr namePtr = DyldGetImageName(i);
            IntPtr header = DyldGetImageHeader(i);
            if (namePtr == IntPtr.Zero || header == IntPtr.Zero)
                continue;
            string imageName = Marshal.PtrToStringAnsi(namePtr);
            if (imageName == null || !imageName.Contains("UnityFramework", StringComparison.OrdinalIgnoreCase))
                continue;

            long slide = DyldGetImageVmaddrSlide(i).ToInt64();
            // mach_header_64: magic(4) cputype(4) cpusubtype(4) filetype(4) ncmds(4)
            // sizeofcmds(4) flags(4) reserved(4) = 32 bytes
            int ncmds = Marshal.ReadInt32(header, 16);
            IntPtr cursor = IntPtr.Add(header, 32);
            const uint LC_SEGMENT_64 = 0x19;
            for (int c = 0; c < ncmds; c++)
            {
                uint cmd = (uint)Marshal.ReadInt32(cursor, 0);
                uint cmdsize = (uint)Marshal.ReadInt32(cursor, 4);
                if (cmd == LC_SEGMENT_64)
                {
                    // segment_command_64: cmd(4) cmdsize(4) segname(16) vmaddr(8) vmsize(8) ...
                    string seg = Marshal.PtrToStringAnsi(IntPtr.Add(cursor, 8), 16)?.TrimEnd('\0');
                    if (seg == "__TEXT")
                    {
                        long vmaddr = Marshal.ReadInt64(cursor, 24);
                        long vmsize = Marshal.ReadInt64(cursor, 32);
                        name = Path.GetFileName(imageName);
                        baseAddress = (nint)(vmaddr + slide);
                        size = (int)vmsize;
                        return true;
                    }
                }
                if (cmdsize < 8) break;
                cursor = IntPtr.Add(cursor, (int)cmdsize);
            }
        }
        return false;
    }

    [ModuleInitializer]
    internal static void Initialize()
    {
        if (!IsIOS)
            return;

        NativeLibrary.SetDllImportResolver(typeof(IOSUnityFramework).Assembly, Resolve);
    }

    /// <summary>
    ///     Resolved UnityFramework Mach-O path, or null if not found.
    /// </summary>
    public static string UnityFrameworkPath => EnsureResolved().path;

    /// <summary>
    ///     Resolved UnityFramework handle, or IntPtr.Zero if not found.
    /// </summary>
    public static IntPtr Handle => EnsureResolved().handle;

    private static IntPtr Resolve(string name, Assembly assembly,
                                  DllImportSearchPath? searchPath)
    {
        if (!IsIOS)
            return IntPtr.Zero;

        // All IL2CPP native entry points in IL2CPP.cs use "GameAssembly".
        // Also accept the Windows/Android/Linux names used by third-party plugins.
        if (name != "GameAssembly" && name != "GameAssembly.dll" &&
            name != "GameAssembly.dylib" && name != "UserAssembly" &&
            name != "UserAssembly.dll" && name != "libil2cpp" &&
            name != "libil2cpp.so")
            return IntPtr.Zero;

        return EnsureResolved().handle;
    }

    private static (IntPtr handle, string path) EnsureResolved()
    {
        lock (s_lock)
        {
            if (s_resolved)
                return (s_handle, s_path);
            s_resolved = true;

            // First check whether UnityFramework is already loaded in the process
            // (the Unity app almost always loads it before any mod runs).
            IntPtr existing = dlopen(null, RTLD_NOW);
            if (existing != IntPtr.Zero && dlsym(existing, "il2cpp_init") != IntPtr.Zero)
            {
                s_handle = existing;
                s_path = "(loaded UnityFramework)";
                return (s_handle, s_path);
            }

            string appBundle = GetAppBundlePath();
            if (string.IsNullOrEmpty(appBundle))
                return (IntPtr.Zero, null);

            foreach (string candidate in FindCandidates(appBundle))
            {
                if (!File.Exists(candidate))
                    continue;
                IntPtr h = dlopen(candidate, RTLD_NOW);
                if (h == IntPtr.Zero)
                    continue;
                if (dlsym(h, "il2cpp_init") == IntPtr.Zero)
                    continue;
                s_handle = h;
                s_path = candidate;
                return (s_handle, s_path);
            }

            return (IntPtr.Zero, null);
        }
    }

    private static string GetAppBundlePath()
    {
        var buf = new byte[1024];
        uint size = (uint)buf.Length;
        if (NSGetExecutablePath(buf, ref size) != 0)
            return null;
        int nul = Array.IndexOf(buf, (byte)0);
        string exe = System.Text.Encoding.UTF8.GetString(buf, 0, nul < 0 ? buf.Length : nul);
        int slash = exe.LastIndexOf('/');
        if (slash <= 0)
            return null;
        string dir = exe.Substring(0, slash);
        int app = dir.LastIndexOf(".app/", StringComparison.Ordinal);
        return app >= 0 ? dir.Substring(0, app + 4) : dir;
    }

    private static string[] FindCandidates(string appBundle)
    {
        var result = new System.Collections.Generic.List<string>();
        string frameworks = Path.Combine(appBundle, "Frameworks");
        result.Add(Path.Combine(frameworks, "UnityFramework.framework", "UnityFramework"));
        result.Add(Path.Combine(appBundle, "UnityFramework.framework", "UnityFramework"));
        if (Directory.Exists(frameworks))
        {
            foreach (string dir in Directory.GetDirectories(frameworks, "*.framework"))
            {
                string name = Path.GetFileName(dir).Replace(".framework", "");
                result.Add(Path.Combine(dir, name));
            }
        }
        return result.ToArray();
    }
}
