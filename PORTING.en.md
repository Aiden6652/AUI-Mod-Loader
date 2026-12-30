# BepInEx 6 → iOS full source-level porting checklist

[简体中文](PORTING.md) · [한국어](PORTING.ko.md)

Scope: **the entire load chain**, not a single BepInEx. All managed components are included as source and compiled via `ProjectReference`, with zero chained NuGet binary references; every iOS difference is implemented at source level, without feeding variables to upstream or adding an adapter layer.

## Components and versions

| Component | Upstream version | Location | Build |
|---|---|---|---|
| BepInEx 6 | 6.0.0 | `upstream/BepInEx` | source |
| HarmonyX (0Harmony) | v2.10.2 | `chain/HarmonyX` | source |
| MonoMod.Utils / RuntimeDetour / Common | v22.07.31.01 | `chain/MonoMod` | source |
| Il2CppInterop (Common/Runtime/Generator/HarmonySupport) | v1.6.0 | `chain/Il2CppInterop` | source |
| Dobby | b0176de | `chain/Dobby` + `ios-host/dobby` | iOS source rebuild |
| MonoVM host | .NET 8 Mono ios-arm64 | `ios-host` | arm64 dylib |

## Source-level iOS changes

### 1. BepInEx (`upstream/BepInEx`)
- `BepInEx.Core/IOS/IOSPlatform.cs` (new): `_NSGetExecutablePath` / `NSHomeDirectory`, `.app` bundle and UnityFramework discovery, writable `Documents/BepInEx` root.
- `BepInEx.Core/Paths.cs`: iOS root mapping (`GameRootPath`/`BepInExRootPath`/`GameDataPath`/`ManagedPath`/`PluginPath`/`ConfigPath`/`CachePath`), resolved via libSystem instead of `HOME`.
- `BepInEx.Preloader.Core/PlatformUtils.cs`: embedded Mono reports MacOSX on iOS; uses iOS-specific filesystem markers to detect `Platform.iOS | Bits64 | ARM`, avoids macOS-only `sysctl` branches.
- `BepInEx.Preloader.Core/EnvVars.cs`: `SetIOS` populates Doorstop fields natively; `LoadVars` does not overwrite on iOS.
- `Runtimes/Unity/BepInEx.Unity.IL2CPP/IOS/IOSDoorstop.cs`, `IOSNative.cs` (new): iOS entry, UnityFramework `dlopen` + `il2cpp_init` check, path creation.
- `DoorstopEntrypoint.cs`: skips `Global\` Mutex, MessageBox, NotifySend on iOS; exception logs go to `Documents/BepInEx`.
- `UnityPreloadRunner.cs`: Cecil platform assembly directory derived from `Paths.ManagedPath`.
- `Preloader.cs`, `IL2CPPChainloader.cs`, `Il2CppInteropManager.cs`: `GameAssembly` → UnityFramework; metadata path `{GameDataPath}/Managed/Metadata/global-metadata.dat`; disables runtime download of base libraries and xref scanning.
- All `PackageReference` (HarmonyX / MonoMod) switched to in-tree `ProjectReference`.

### 2. MonoMod / HarmonyX (`chain/MonoMod`, `chain/HarmonyX`)
- `MonoMod.Common/RuntimeDetour/Platforms/Native/DetourNativeIOSPlatform.cs` (new): implements `IDetourNativePlatform`; AArch64 trampoline writes go through host `BepInEx6IOS_*` native page flipping (`vm_read` + signed page to anonymous page + strict W^X), `FlushICache` via `sys_icache_invalidate`, `MemAlloc` via `MAP_JIT`, bypassing the `mprotect`/libc/Mono backends that fail on iOS and ARM shellcode cache flushing.
- `MonoMod.Common/RuntimeDetour/DetourHelper.cs`: `DetourHelper.Native` selects `DetourNativeIOSPlatform` on iOS.
- HarmonyX `NativeDetourMethodPatcher` automatically follows the iOS backend via `NativeDetour`; no compatibility-layer patch in HarmonyX source.
- HarmonyX `MonoMod.RuntimeDetour` package reference switched to in-tree `ProjectReference`.

### 3. Il2CppInterop (`chain/Il2CppInterop`)
- `Il2CppInterop.Runtime/IOS/IOSUnityFramework.cs` (new): `[ModuleInitializer]` registers `NativeLibrary.SetDllImportResolver`, mapping 300+ `[DllImport("GameAssembly")]` in `IL2CPP.cs` to UnityFramework at source level; also parses dyld `__TEXT` segments for real base/size.
- `Il2CppInterop.Runtime/IOS/Il2CppImageInfo.cs` (new): replaces `ProcessModule` abstraction; `InjectorHelpers.cs` / `MemoryUtils.cs` no longer depend on `Process.GetCurrentProcess().Modules` (unsupported on .NET 8 Mono iOS) or hardcoded `GameAssembly.dll`.
- `Il2CppInterop.Common/XrefScans/XrefScannerLowLevel.cs`: disables x86-only Iced decoding / raw reads of execute-only pages on iOS ARM64; `InjectorHelpers.FindClassInit` uses native `il2cpp_*` exports instead.
- `Il2CppInterop.HarmonySupport`: package reference switched to in-tree `HarmonyX`.

### 4. Dobby (`ios-host/dobby`, `chain/Dobby`)
- All brk paths removed (debug JIT below iOS 26 does not need them):
  - `InstructionRelocationARM64.cc.patched`: source instruction read via `vm_read`
  - `InterceptRouting.cpp.patched`: original prologue save via `vm_read`
  - `code-patch-tool-darwin.cc.patched`: `vm_read` source page + signed page to anonymous page + microsecond thread freeze + self-write routing (no brk)
- `rebuild_dobby_ios.sh` rebuilds three `.o` from matching commit `b0176de` in `chain/Dobby` and replaces them in `libdobby.a`.
- `dobby_shim.c`: only bridges the two-phase `DobbyPrepare/Commit/Destroy` API; does not change permissions.

### 5. Native host (`ios-host`)
- `host.c`: generic iOS MonoVM host with game-specific logic stripped (embedded blobs, game timing gates, two-phase Start, cctor DEFER, forced plugin injection), keeping the full generic iOS MonoVM runtime (see section 8).
- `code_page.c` (new): shared code-page primitives for MonoMod / Il2CppInterop / Dobby (`BepInEx6IOS_ReadCode/WriteCode/MakeWritable/MakeExecutable/WriteTrampoline/AllocTrampoline/FlushICache`), same strategy as the Dobby patches.
- `build-ios.sh`: packages all chain DLLs into `BepInEx/core`, compiles host and code_page, cross-compiles arm64 iPhoneOS dylib, verifies key exported symbols.

### 6. Self-built MonoVM (`ios-host/mono/build_mono_ios.sh`)
- Official `Microsoft.NETCore.App.Runtime.Mono.ios-arm64` `libmonosgen-2.0.a` **cannot start on iOS**: `mono_arch_init` calls `mini_get_breakpoint_trampoline()` while `MONO_ARCH_HAVE_SDB_TRAMPOLINES` is undefined, hitting `g_assert_not_reached()`; it also lacks iOS W^X write-window flipping and dllmap support.
- Built from `dotnet/runtime v8.0.32` source with generic iOS patches:
  - `mini-arm64.c` skips sdb breakpoint trampoline
  - `config.h.in` neutralizes `DISABLE_JIT` / `DISABLE_DLLMAP` / `HAVE_PTHREAD_JIT_WRITE_PROTECT_NP`
  - `mono-codeman.c` + `mono-mmap.c` active write-window flipping (per-page `mprotect` W^X, avoiding the unexported `pthread_jit_write_protect_np` on iOS)
  - `libpthread.tbd` pjwp symbol stub, memory barrier fallback, metadata column-width corruption fallback
- CI builds in a separate job and caches output (`actions/cache` key includes script hash).

### 7. AAPCS64 native→managed bridge (`ios-host/aapcs64_stub.S`, `Il2CppDetourMethodPatcher`)
- AAPCS64 passes >16-byte return buffers in hidden register `x8` (not `arg0` as in x64 SysV), and HFAs return via `v0-v3`; managed IL signatures cannot express `x8`.
- `aapcs64_stub.S`: generic assembly bridge saves/restores x0-x7, q0-q7, x8, x30, x19/x20, captures x8 into TLS and publishes it to the managed trampoline, normalizing x8 / x0-x1 / v0-v3 returns by `ret_class`.
- `code_page.c`: `BepInEx6IOS_CreateAapcs64Stub` generates a per-instance stub on a MAP_JIT page (movz/movk x17=config, x16=bridge, br x16).
- `Il2CppDetourMethodPatcher`: iOS ARM64 branch recursively detects HFA via `il2cpp_class_get_fields`, generates a void-return trampoline and writes TLS sret with `cpblk`, covering large/small structs, HFA, and primitive return classes; skips write-back on exception via a `succeeded` flag.

### 8. Host runtime and crash forensics (`ios-host/host.c`)
- `NSHomeDirectory()` replaces `getenv("HOME")` in sync with managed `IOSPlatform.cs`; `IOSDoorstop.Start()` is called on the real main thread after `mono_thread_attach`, never on the dyld constructor stack.
- Sets `MONO_DEBUG=explicit-null-checks` and `MONO_GC_PARAMS=major=marksweep` before `mono_jit_init`.
- **Raw disk write marker** (constructor line 1 `open/write/fsync`) leaves a final step even before SIGKILL; `.prev` log rotation prevents restarts from wiping crash evidence; `stderr/stdout` pipe captures mono assertion messages.
- **`PT_TRACE_ME`** clears `CS_HARD`/`CS_KILL` and sets `CS_DEBUGGED` (`CS_DEBUGGED` only prevents killing; signed page mapping is still rejected by `CS_HARD`), with `PT_SIGEXC` + `EXC_SOFTWARE` ports so traced processes do not hang on signals.
- **mach exception ports** (task level + all-thread thread level refreshed every 0.5s against debugserver overwriting the task port); `EXC_BAD_ACCESS` prints fault address/PC/registers/PC_CTX before BSD signal and replies `KERN_FAILURE` to forward to mono.
- **Chained SIGSEGV/SIGBUS/SIGABRT/SIGILL handlers**: recursion sentinel against double-fault, same-page throttling, fault page prot/max/share and PC/LR page evidence; instruction-fetch faults on private anonymous JIT pages wait for Mono's active write window to close, then flip in place to R-X + flush icache, otherwise forward to mono's original handler.
- **R261/R265 full self-heal chain** (on-device verified, adapted to this repo's naming/paths):
  - R261 W^X fetch fault: spin 8192 (~819ms) waiting for Mono's active write window; never flip while the window is open; only when closed and the page lacks X does `vm_protect` switch to R-X + `sys_icache_invalidate`, cap 4096 per page.
  - R262/R264/R265 bad-branch redirect: when `x16/x17 == PC` and ("PC and `pc-4` all zero" or "PC page `max` permanently non-executable"), verifies LR page is R-X and belongs to UnityFramework/BepInEx6IOS, then **unconditionally CPU-reads `*(volatile uint32_t*)(lr-4)`** (`vm_read_overwrite` on shared `__TEXT` returns success but fills zeros in chained handlers), decodes `bl imm26` / `blr Xn`, and corrects PC to the real executable target with `LR` untouched so the AOT function executes and returns normally. Current cap 256 to prevent loops; next step syncs to 4096. Valid W^X windows (max includes X and PC is a valid JIT instruction) are never hijacked.
- **JIT smoke** E/F/G/A/B/C/D six routes (`vm_region_64` real protection checks to detect fake `mprotect` success); debug JIT wait 60s (overridable by `BEPINEX6_JIT_WAIT_MS`); 8MB boot thread stack + main-thread `CFRunLoopRunInMode` pump, matching PC Doorstop synchronous blocking semantics while avoiding watchdogs.
- Unity version differences: `IOSNative.FindGlobalMetadata()` multi-layout search for `global-metadata.dat` instead of a hardcoded path.

## Pending on-device verification
1. `aapcs64_stub.S` PAC / `blr` behavior on target iOS + arm64e, and HFA return coverage across Unity versions.
2. Interaction between self-built MonoVM active write window and the host six-route JIT smoke on specific iOS + debugger combinations; extend page-level SIGBUS self-heal thresholds if needed.
3. `UnityFramework` load timing, `il2cpp_init` export name, and metadata location across Unity versions.
4. Full on-device PC mod regression (Harmony patch / Il2CppInterop calls).
5. Sync cap 4096 and the `NativeClassPtr == 0` fallback patch, then retest on device.
