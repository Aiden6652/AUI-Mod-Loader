using System;
using System.Diagnostics;
using System.Linq;
using Il2CppInterop.Runtime.IOS;

namespace Il2CppInterop.Runtime;

/// <summary>
///     Platform-neutral description of the native IL2CPP code image.
///     On desktop it wraps ProcessModule (GameAssembly.dll / libil2cpp.so);
///     on iOS it comes from the dyld UnityFramework __TEXT segment, because
///     Process.Modules is unavailable and the image name is not GameAssembly.
/// </summary>
public sealed class Il2CppImageInfo
{
    public string ModuleName { get; init; }
    public nint BaseAddress { get; init; }
    public int ModuleMemorySize { get; init; }

    public static Il2CppImageInfo Get()
    {
        if (IOSUnityFramework.IsIOS &&
            IOSUnityFramework.TryGetImageInfo(out string name, out nint addr, out int size))
            return new Il2CppImageInfo
            {
                ModuleName = name,
                BaseAddress = addr,
                ModuleMemorySize = size
            };

        ProcessModule module = Process.GetCurrentProcess()
            .Modules.OfType<ProcessModule>()
            .Single(x => x.ModuleName is "GameAssembly.dll" or "GameAssembly.dylib"
                             or "GameAssembly.so" or "UserAssembly.dll" ||
                         string.Equals(x.ModuleName, "GameAssembly.dll",
                                       StringComparison.OrdinalIgnoreCase));

        return new Il2CppImageInfo
        {
            ModuleName = module.ModuleName,
            BaseAddress = module.BaseAddress,
            ModuleMemorySize = module.ModuleMemorySize
        };
    }
}
