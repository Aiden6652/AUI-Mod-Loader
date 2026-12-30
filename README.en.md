# iceInEx

> **Ice star `iceinex` branch**: this branch replaces the Ice star load chain with the full iceInEx chain (source-level native iOS port of BepInEx 6). `main` keeps its existing load chain untouched.

> **Full source-level native iOS (arm64) port of the complete BepInEx 6 load chain**
> Targets debug JIT (StikDebug / debugserver attach, `CS_DEBUGGED`). PC mods (including Il2CppInterop) are untouched.
> The current self-heal chain is R261/R265; CI packaging and on-device verification are in progress, no release candidate yet.

[简体中文](README.md) · [한국어](README.ko.md)

## Scope

iceInEx is an iOS native port built from the official BepInEx 6 repository, not a Windows-only source with an adapter layer. The entire chain (BepInEx, HarmonyX, MonoMod.RuntimeDetour/Utils, Il2CppInterop, Dobby, Chainloader, self-built MonoVM host) is included as source and compiled via `ProjectReference`, with zero chained NuGet binary dependencies. iOS path mapping, UnityFramework loading, metadata discovery, code-page flipping, and ARM64 detours are all implemented at source level, without feeding variables to upstream via environment variables.

Relation to [Ice star](https://github.com/Aiden6652/Ice-star): once iceInEx is complete and verified to load on device, its load chain will replace the one in Ice star. Until then, Ice star keeps maintaining its own load chain.

## Startup chain

```
Inject libiceinex.dylib (raw disk write marker on constructor line 1 → PT_TRACE_ME clears CS_HARD)
  └─ 8MB boot thread + main-thread CFRunLoop pump (PC Doorstop synchronous blocking semantics)
  └─ Wait for CS_DEBUGGED / P_TRACED (default 60s, overridable by BEPINEX6_JIT_WAIT_MS)
  └─ JIT write-route smoke E/F/G/A/B/C/D (vm_region_64 real protection checks)
  └─ mach exception ports (task + all-thread thread-level) + stdio pipe capture
  └─ MonoVM (self-built dotnet/runtime v8.0.32 + iOS JIT/W^X patches, MAP_JIT, pure IL BCL)
  └─ Chained crash forensics + JIT page SIGBUS self-heal + R261/R265 bad-branch redirect
  └─ dllmap: libSystem.* shim / dobby / GameAssembly* → this dylib / UnityFramework
  └─ Main thread mono_thread_attach + load iceinex/core/BepInEx.Unity.IL2CPP.dll
       └─ IOSDoorstop.Start()
            └─ EnvVars.SetIOS() + native UnityFramework discovery
            └─ UnityPreloaderRunner.PreloaderMain()
                 └─ Paths.cs / PlatformUtils.cs / Il2CppInteropManager.cs (iOS native branches)
                 └─ IL2CPPChainloader.Initialize() → Execute() → HarmonyX → plugins
```

## Source-level iOS changes (`upstream/BepInEx/`)

| File | Change |
|---|---|
| `BepInEx.Core/IOS/IOSPlatform.cs` | New: `_NSGetExecutablePath` / `NSHomeDirectory` for `.app`, writable `Documents/BepInEx` root |
| `BepInEx.Core/Paths.cs` | `GameRootPath`→`Documents`, `BepInExRootPath`→`Documents/BepInEx`, `GameDataPath`→bundle/UnityFramework |
| `BepInEx.Preloader.Core/PlatformUtils.cs` | Embedded Mono reports MacOSX on iOS; switched to iOS-specific filesystem markers; frozen protection + 64-bit ARM flags |
| `BepInEx.Preloader.Core/EnvVars.cs` | `SetIOS()` fills Doorstop fields directly, bypassing environment variables |
| `Runtimes/Unity/BepInEx.Unity.IL2CPP/IOS/` | `IOSDoorstop` native entry, `IOSNative` UnityFramework loading and metadata discovery |
| `DoorstopEntrypoint.cs` / `UnityPreloadRunner.cs` | iOS log directory, skip Windows Mutex/MessageBox/NotifySend; Cecil BCL path check |
| `IL2CPPChainloader.cs` / `Preloader.cs` / `Il2CppInteropManager.cs` | `GameAssembly` → `UnityFramework`; metadata path, disable runtime interop generation and xref |

## Code-page self-write and bad-branch self-heal

- **execute-only code-page flipping (no brk)**: `ios-host/dobby/` includes three `.o` files rebuilt from the matching Dobby commit `b0176de`: `InstructionRelocationARM64.cc.patched`, `InterceptRouting.cpp.patched`, `code-patch-tool-darwin.cc.patched` (`vm_read` whole-page source read + signed page to anonymous page + microsecond thread freeze + self-write routing + `vm_write` read-back verification). `dobby_shim.c` only wraps BepInEx 6 two-phase `DobbyPrepare`/`DobbyCommit`/`DobbyDestroy`; upstream `dobby.cpp.o` is removed to avoid write-back crashes.
- **R261 W^X instruction-fetch fault**: spins 8192 times waiting for Mono's active write window to close; only when closed and the page lacks X does it `vm_protect` back to R-X + `sys_icache_invalidate`, cap 4096 per page.
- **R262/R264/R265 bad-branch redirect**: when `x16/x17 == PC` and ("PC and `pc-4` all zero" or "PC page `max` permanently non-executable"), verifies LR page is R-X and belongs to UnityFramework/iceInEx, then **unconditionally CPU-reads `*(volatile uint32_t*)(lr-4)`** (`vm_read_overwrite` on shared `__TEXT` returns success but fills zeros in chained handlers), decodes `bl imm26` / `blr Xn`, and corrects PC to the real target while leaving `LR` untouched. Current cap 256; next step syncs to 4096.
- **Managed side**: `DetourNativeIOSPlatform.cs` uses `iceinex_*` native page flipping; `IOSUnityFramework.cs` registers `DllImportResolver` via `[ModuleInitializer]` to map 300+ `[DllImport("GameAssembly")]` to UnityFramework; `aapcs64_stub.S` + `Il2CppDetourMethodPatcher` handle `x8` sret and HFA return normalization.

## Repository layout

| Path | Description |
|---|---|
| `upstream/BepInEx/` | BepInEx 6 upstream source copy + iOS native branch |
| `chain/HarmonyX/` | HarmonyX v2.10.2 source |
| `chain/MonoMod/` | MonoMod v22.07.31.01 source (incl. Common + iOS detour platform) |
| `chain/Il2CppInterop/` | Il2CppInterop v1.6.0 source (incl. iOS DllImportResolver / dyld discovery) |
| `chain/Dobby/` | Dobby `b0176de` matching source (for iOS rebuild) |
| `ios-host/host.c` | iOS native MonoVM host + JIT route probing + crash forensics/SIGBUS self-heal |
| `ios-host/code_page.c` | Shared execute-only code-page primitives (vm_read / signed-to-anonymous / MAP_JIT / AAPCS64 stub generator) |
| `ios-host/aapcs64_stub.S` | AAPCS64 native→managed bridge (x8 sret / HFA return normalization) |
| `ios-host/dobby_shim.c` | Dobby two-phase API bridge |
| `ios-host/dobby/` | iOS arm64 `libdobby.a`, source patches, rebuild script |
| `ios-host/mono/build_mono_ios.sh` | Self-build patched MonoVM from dotnet/runtime v8.0.32 |
| `ios-host/build-ios.sh` | Self-build MonoVM, rebuild Dobby, link dylib, assemble core package |
| `.github/workflows/build-ios.yml` | Actions: full-chain source build + cached MonoVM + iOS host cross-compile, outputs `iceinex` |

## Building

Pushing the `iceinex` branch triggers Actions (**Ice star (iceinex chain)**); download the `iceinex` artifact:

```
libiceinex.dylib
iceinex/core/*.dll        # .NET 8 pure IL BCL + full BepInEx 6 chain + dependencies
iceinex/config/iceinex.cfg
native/libSystem.*.dylib  # fallback
```

## Deployment

1. Decrypt the target IPA and inject `libiceinex.dylib` into `*.app/`
2. Copy `iceinex/core/` into `*.app/iceinex/core/` (read-only bundle; host syncs to `Documents/iceinex/core` on first launch)
3. Re-sign with `com.apple.private.skip-library-validation` and `dynamic-codesigning`
4. Attach debug JIT, then launch the app
5. Plugins go to `$HOME/Documents/iceinex/plugins/`; host log is `$HOME/Documents/iceinex/iceinex-host.log`

## Host environment variables (host only)

| Variable | Effect |
|---|---|
| `BEPINEX6_JIT_WAIT_MS` | Debugger attach timeout (default 60000ms) |
| `BEPINEX6_IOS_UNITY_FRAMEWORK` | Manual UnityFramework path (default auto-discovery) |

## Documentation

- [Porting checklist](PORTING.en.md)
- [Quick start](QUICKSTART.en.md)

## Third-party components

- BepInEx 6 — LGPL-2.1-only
- .NET 8 MonoVM (`Microsoft.NETCore.App.Runtime.Mono.*`) — MIT
- Dobby (jmpews/Dobby, `b0176de`) + iOS execute-only patches
