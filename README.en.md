# Ice star

> **Current version: R290 (2027-01-01, in development, no release candidate)**
> Injects a single dylib on iOS to load the BepInEx 6 managed chain and HarmonyX mods for an AOT IL2CPP game.
> No IPA rewriting, no mod DLL changes, no changes to PC native multiplayer.

[简体中文](README.md) · [한국어](README.ko.md)

## Scope

Ice star is a BepInEx/IL2CPP mod load host for non-jailbroken iOS. The game itself is **AOT IL2CPP**, not Mono. The embedded arm64 MonoVM only provides JIT for mod IL; game code always runs as Unity AOT native code. Mod assemblies are untouched, with the goal of matching PC behavior.

Relation to the sister project [iceInEx](https://github.com/Aiden6652/iceInEx): iceInEx is a native iOS port of the official full BepInEx 6 chain. Once it passes on-device verification, its load chain will replace the one in Ice star. Until then, Ice star keeps maintaining and advancing the current load chain.

This project is local client-side technical research only. It has no official connection to the game publisher or mod authors and does not touch official servers.

## On-device progress

Test device: iPad16,3 / iOS 18.6 / M4, JIT enabled.

| Version | Key result |
|---|---|
| R260 | AOT disassembly pinpointed the bad branch: a single hijacked `bl`. PC is now corrected to the real `bl imm26` target from `LR-4`, leaving `LR` untouched |
| R261 | First entry into mod `LoadInternal`, `PatchAll seq=339 ok=330`; tightened W^X instruction-fetch faults |
| R262 | Tightened bad-branch criteria to "PC and `pc-4` both readable and all zero", avoiding false positives on valid AOT prologues; added `blr Xn` support |
| R263 / R264 | Found that `vm_read_overwrite` returns `KERN_SUCCESS` but fills zeros when reading UnityFramework `__TEXT` inside chained signal handlers; switched to unconditional CPU read `*(volatile uint32_t *)(lr-4)` |
| R265 | Expanded bad-branch criteria to "PC page permanently non-executable"; on device `PatchAll seq=339 ok=330`, `Chainloader startup complete`, 13 instruction-fetch faults all self-healed, 256 bad-branch redirects succeeded but hit the 256 cap |
| R266 | Raised bad-branch cap from 256 to 4096; added a Cecil tool to fall back `Il2CppObjectBase.TryCast<T>` / `UnboxUnsafe<T>` to `GetNativeClassPointer(typeof(T))` and write back when `NativeClassPtr == 0` |
| R267 | On-device 283 bad-branch redirects without hitting the cap; fixed the null-`this` NRE in `UnityAction`2.op_Addition` (`TryCast` / `Cast` / `UnboxUnsafe` guard `this == null -> default(T)`); added PC-on-UDF data-page bad-branch detection |
| R268 | Fixed the R267 IL regression: the null-`this` guard `brtrue` jumped past the R266 `NativeClassPtr` fallback prefix, restoring `TryCast[Object]` `ArgumentException`; prefix is now emitted before the guard and `brtrue` lands on the prefix entry, with stack verification on the final IL layout |
| R269 | R268 on-device managed layer fully clean (`Error loading [NebulaLoader]` gone); added `(LR,target)` bad-branch pair confirmation so after 4 hits redirection no longer depends on PC instruction bytes, fixing the leak at PC landing on pointer data after 565 redirects |
| R270 | Unified bad-branch dispatch at the top of the fault handler: accepts `x16/x17 == PC`, five PC anomaly signals (all-zero / `max` without X / unmapped / UDF / confirmed pair), no image restriction on LR or target, and spin recheck when the target is transiently in a W^X window; `(LR,target)` confirmed at ≥2 hits, 64 slots, confirmed pairs exempt from the 4096 cap |
| R290 | R289 full on-device stack pins the frame-one `NullReferenceException` to `UnityHelper.CreateObject` → `Transform.SetParent`. IL disassembly proves the only cause is `GameObject::get_transform()` returning null (interop `il2cpp_runtime_invoke` returns 0 and `RaiseExceptionIfNecessary(0)` does not throw). R290 adds stack-neutral by-name method re-resolution fallback plus `[R290]` pointer logging to `GameObject::.ctor(string)` / `::get_transform()` in `UnityEngine.CoreModule.dll`; normal path unchanged, zero skips, zero fakes, UnityFramework untouched, PC parity preserved |
| R291 | Introduced il2cpp_resolve_icall direct call and host nebula_diag_p/m diagnostics; CI green, but self-review found the icall-success branch fell through to the original il2cpp_runtime_invoke (double ctor, get_transform result overwritten by 0), fixed in R294 |
| R292 | Fixed R291 icall-success fall-through; on-device BUILD=bed5095 proves `get_transform icall=0x116e65410` resolved, but `calli` pushed args/function pointer in wrong order causing SIGSEGV, fixed in R294 |
| R293 | Fixed `calli` argument/function-pointer push order; on-device BUILD=4a4e643 proved the icall executed but threw `Il2CppExceptionWrapper` → SIGABRT, superseded by R294 by-name re-resolution on the original runtime_invoke path |
| R294 | R290 on-device (BUILD=c0509d0) proves baked NativeMethodInfoPtr is nonzero while il2cpp_runtime_invoke returns 0 and by-name retry still returns 0 (same family as R245: unbound iOS icall methodPointer). R294 resolves the native icall directly via il2cpp_resolve_icall and invokes it with calli in `GameObject::.ctor(string)` / `::get_transform()`, plus host-exported `nebula_diag_p/m` via hlog; zero skips, zero fakes, UnityFramework untouched, PC parity preserved on icall hit, branch past the original invoke/R290 retry block to avoid double ctor and a 0-overwritten result; R292b on-device (BUILD=bed5095) proved get_transform icall resolved but calli stack order was reversed; R294 swaps argument/function-pointer push order (CLI calli requires the pointer on top); disable icall direct call; after `ldsfld NativeMethodInfoPtr_*` check readability, and when baked is 0 or unreadable re-resolve by `il2cpp_class_get_method_from_name` and write back the static field before the original `il2cpp_runtime_invoke`; host diagnostics add page prot/max/share |
| R294b/c | Fixed Mach field `sharing` to `shared` for CI; R294c further fixed the legacy R125 `vm_region_64` check (`a != page` misclassified valid MethodInfo in the middle of a region as unreadable, directly explaining nonzero baked pointer yet invoke=0 and by-name retry still 0), switching to `vm_read_overwrite` on 16 bytes plus corrected page-info lookup; CI `53140907728` / `53140907856` green, zero skip, UnityFramework untouched, PC multiplayer identical |
| R295 | R294c on-device (`BUILD=2732157`) proved the R125 check bug fixed and baked MethodInfo `readable=1 methodPointer!=0`; `CreateObject` NRE advanced to `UnityEngine.Object.op_Inequality` (same R245 family). R295 adds host `nebula_method_resolve` to rebind `methodPointer==0` generically at `il2cpp_runtime_invoke` via official IL2CPP name-based APIs, plus by-name fallback for `Object::op_Inequality/op_Equality`; normal path unchanged, zero skip, UnityFramework untouched, PC multiplayer identical |
| R296 | Patch-chain cleanup (pure structural refactor, zero behavior change): removed the R291–R293 disabled icall direct-call dead branches in `patch_r291` (~120 unreachable IL lines, unused `nebula_diag_p` / `CallSite`), unified four by-name rebind sites into `EmitBynameRebind`; extracted `run_patch` in `build_ios.sh` for 19 duplicated patch runners; all 40 patch invocations and args verified identical, four-method IL stack check and idempotency pass, log tags unchanged; zero skip, UnityFramework untouched, PC multiplayer identical |
| R289 | R288 on-device (`BUILD=92171523`) proves the 120Hz `NebulaPump` works: `MoveNext ENTER` fires for the first time, but frame one throws `NullReferenceException` → `MoveNext RET=0` ends the coroutine and `NebulaLog.txt` stays 37 bytes. The old R88 chain only scans .NET field names, missing Mono CoreLib stack traces. R290 adds `Exception.StackTrace` getter + `mono_object_to_string()` (`Exception.ToString()` with stack and `InnerException`) at the C exception chain, no IL change and no guessed nullguards; real fix after the real stack is captured. Zero skips/forgery, no UnityFramework modification/replacement, PC-consistent multiplayer |\n| R288 | R287 on-device (`BUILD=6d13829`) proves the JIT W^X livelock is fixed (`合法 JIT W^X 窗口已恢复 166`, `活锁熔断 4`, heartbeat `ticks=4300`, UnityDL 120Hz, no exceptions), yet `MoveNext` stays 0 and `NebulaLog.txt` is 37 bytes → on iOS, Unity fails to drive ClassInjector-injected coroutines. R288 adds static `NebulaPump()` to `Il2CppManagedEnumerator`: `.ctor` registers instances, drives the original `MoveNext` per frame (all `[R283-M]` probes preserved), snapshot+removal on completion, and exits as soon as Unity natively takes over; the host invokes it on the main thread at 120Hz vsync via `mono_runtime_invoke`, equivalent to Unity per-frame scheduling, zero skips/forgery, no UnityFramework modification/replacement, PC-consistent multiplayer |\n| R287 | R286 on-device (`BUILD=11baf77`) disproves displayLink stall: `ts` advances +5s every 5s, `paused=0 stall=0/3`, official `createDisplayLink` never fires; `IME ctor ENTER` appears yet `MoveNext` stays 0. Root cause: R285 misclassifies Mono JIT private 256KB transient W^X windows (`prot=0x3 max=0x7 share=0`) as bad branches, redirecting PC onto an `ldr x16,#imm; br x16` thunk that jumps back into the same RW page, creating a `hits=1024/2048` livelock that stalls coroutine scheduling. R287 first spins up to 5s for the PC page to regain R-X and re-executes in place with zero redirection, plus an 8-hit livelock breaker; zero skips/forgery, no UnityFramework modification/replacement, PC-consistent multiplayer |\n| R286 | R285 on-device (`BUILD=23c8626`) confirms `[R272]` bad-branch redirection fired twice (`prot=0x3 max=0x3`), SIGBUS is gone, heartbeat holds at `ticks=1500`, and `[R283-M] WrapToIl2Cpp ENTER` + `IME ctor ENTER` appear for the first time, yet `MoveNext` stays 0 and t0 still sits 120/125 in `mach_msg2_trap` → coroutine constructed but Unity is not advancing native frames. Heartbeat reads `[UnityAppController _displayLink].timestamp/paused` read-only every 5s; only after 3 consecutive stalled timestamps does it call official `-[UnityAppController createDisplayLink]` to restore the native frame driver (max 2 times). No UnityFramework modification/replacement, no ivar writes, no lifecycle notifications, zero skips/forgery, PC-consistent multiplayer |\n| R285 | R284 on-device (`BUILD=26c3f4c9`) confirms `[R283-M] WrapToIl2Cpp ENTER` really fires, so `LoadPatch.Prefix` reaches `StartCoroutine` argument wrapping, yet `IME ctor`/`MoveNext` stay 0, heartbeat stops at `ticks=50`, and SIGBUS follows: `prot=0x3(RW,X=0) max=0x7(X)`, `x17==PC=0x14d01a5e0`, `lr=0x11843e108`. Real fix for the R270 bad-branch gate: `pc_noexec270` checked only `max_protection`; now checks whether either current `protection` or `max` lacks X, redirecting PC to the original AOT target decoded from `LR-4`. Guardrails unchanged, zero skips/forgery, no false positives on legal JIT W^X, no UnityFramework modification/replacement, PC-consistent multiplayer |
| R284 | R283 on-device (BUILD=bbde872) caught an illegal IL introduced by the diagnostic instrumentation itself: `WrapToIl2Cpp` entry threw `InvalidProgramException: IL_000a: pop` — `Console.WriteLine(string)` returns void, so `ldstr+call` is already net-stack 0 and the extra `pop` underflows (same family as R127), preventing `CoLoadNebula` from ever starting (black screen, `NebulaLog.txt` 37-byte header only). Removes all 3 stray `pop`s and adds a pre-write IL stack-depth verifier; also fixes `[R283-IMG]` symbolization to pick the nearest base, correcting `mach_msg2_trap` from the false `StoreKit+0x235dcce4` to `libsystem_kernel.dylib+0xce4`. Zero behavior change, no UnityFramework modification/replacement, zero skips/forgery, PC-consistent multiplayer |
| R283 | R282 on-device proves `pause:false` really ran, `_displayLink paused=0`, vsync arrives at 120Hz, yet t0 still sits in `mach_msg2_trap` 107/125 times and `NebulaLog.txt` has only its 37-byte header. R283 removes the ineffective R280/R281/R282 repeated `pause:`/`applicationDidBecomeActive:`/KVC recovery, keeping only the read-only heartbeat; injects stack-neutral `[R283-M]` diagnostics into `WrapToIl2Cpp`/`Il2CppManagedEnumerator::MoveNext` in `BepInEx.Unity.IL2CPP.dll`, and snapshots the dyld image table once at startup so fp-chain LRs print as `<image>+0x<offset>`, pinning down whether Unity drives the loading coroutine and where it stalls. Zero behavior change, no UnityFramework modification/replacement, zero skips/forgery, PC-consistent multiplayer |
| R282 | R281 proves `dlopen UnityFramework` succeeds but `dlsym(UnityPause)=NULL` (hidden C symbol, so case=2 never really called it); local UnityFramework.bin confirms the official ObjC method `-[UnityFramework pause:(bool)]`; R282 sends `pause:false` to the live `+[UnityFramework getInstance]` singleton (internally `UnityPause(0)`) and KVC-inspects/re-attaches `appController._displayLink`; never modifies or replaces UnityFramework, no custom 26+ BRK, zero skips/forgery, PC-consistent multiplayer, 11-inch iPad screen-size hypothesis ruled out |
| R281 | R280 on-device confirms vsync reaches the main thread at 120Hz (`dl_delta=600/5s`, `kCFRunLoopDefaultMode`, zero case=1 hits), yet `UnityPause(0)` was called 0 times → `dlsym(RTLD_DEFAULT)` cannot see UnityFramework symbols, so case=2 never really repaired anything; also confirms the Innersloth animation plays before `LoadPatch.Prefix return false` takes over `SplashManager`, after which `CoLoadNebula` creates `NebulaLogo` on frame 0 and fades in via `Time.deltaTime` (halted main loop = black screen, not screen size). R281 `dlopen`s the already-loaded `UnityFramework` before `dlsym` for `UnityPause`/`UnitySetFrameRate`, and KVC-inspects/restores `UnityAppController._displayLink` + calls `applicationDidBecomeActive:` directly; zero skips/forgery, PC-consistent multiplayer |
| R280 | After R278 proves the Unity main thread halted for 318 rounds, R279 adds a 100ms main-queue heartbeat and CADisplayLink vsync probe; R280 adds conditional auto-repair: **if vsync misses 2 consecutive rounds (case=1)** → rebuild CADisplayLink(Common+Default), `idleTimerDisabled=YES`, `setNeedsLayout`, wake main runloop; **else vsync arrives (case=2)** → `UnityPause(0)`, `UnitySetFrameRate(-1,-1)`, post `UIApplicationDidBecomeActiveNotification` so UnityAppController re-attaches its display link (every 5s for 30s, then back off to 30s). Official native APIs only, zero skips/forgery, PC-consistent multiplayer, boot overlay and attribution untouched |
| R278 | Rules out "iPad screen size pushes the NOS loading animation off-screen": logos sit at world coords (0,0.2,-5)/(0,-0.28,-10) and never read Screen.width/height; R277 logs already prove CoLoadNebula started (WrapToIl2Cpp + Il2CppManagedEnumerator + NebulaLogo mirror-once warning), so the black screen points to alpha fade-in not advancing or PreloadManager stalling. R278 is diagnostic-only: pure-mach 125×8ms t0 PC/LR/x16 pulse per round reports unique_pc and top5 to distinguish running vs halted Unity frames; zero skips/forgery, PC-consistent multiplayer |
| R277 | R276 on-device confirms the 20-byte AOT restore (`readback=OK`, `words` constant over 200 rounds, +0x790 livelock gone, `PatchAll 339/330` + `Chainloader startup complete` + NOS `DebugTools/DataSaver` started), yet all threads then freeze in Mach trap waits (t0 `-47=mach_msg2_trap`, 38 threads `-36=semaphore_wait_trap`, 7 threads `-38=semaphore_timedwait_trap`); R277 is diagnostic-only: group threads by `(pc,lr,x16)` and capture AAPCS64 fp chains and stack words per representative via pure mach calls, identifying the exact lock/port before a targeted fix; zero skips/forgery, PC-consistent multiplayer |
| R276 | Restores the leftover `adrp x17` at `4B4` to fix the R274 hang: R274's `pre4=0x9025f551=adrp x17` proves the Dobby 12-byte stub starts at `target-4` (`0x...4B4`, `adrp/add/br x17`), whose IPA original is `0x17ffce4b` (`b 0x1a81de0`); R274 restored only `4B8~4C7`, leaving `adrp x17` that pollutes x17 and slides `4B4` control flow into the `4B8` prologue with mismatched args/stack; R276 restores `4B4` only when it is `adrp x17`, 20 bytes total with per-word readback, keeping the infinite sampler; zero skips/forgery, PC-consistent multiplayer |
| R275 | Infinite-loop all-thread hang sampling: on R274 the full 16-byte restore returned `readback=OK` and eliminated the livelock and fetch faults, but the device hung inside the original AOT function with zero `[R274] 卡死采样` lines — the sampler exited after 60×0.5s=30s from boot while restore happened ~100s later; R275 loops forever and dumps all threads' `pc/lr/sp/fp/x16/x17` plus the target entry's current 16 bytes every 1s after restore, pinpointing the stopped instruction and detecting any re-overwrite; zero skips/forgery, PC-consistent multiplayer; retains 65536 cap, drift throttling and convergence diagnostics |
| R274 | Restores the full 16-byte AOT entry + all-thread hang sampling: R273 restored the first 8 bytes with `readback=OK` and eliminated the livelock and fetch faults, but the device then hung with no further logs; R274 restores all 16 bytes from IPA `0x1a8e4b8` (`a9be4ff4 / a9017bfd / 910043fd / aa0003f3`, per-word readback), fixing residual inline-hook stub tails; on restore, a pure-mach background sampler dumps every thread's `pc/lr/sp/x16/x17` every 2s (no mono attach, no dladdr, works even under deadlock); zero skips/forgery, PC-consistent multiplayer; retains 65536 cap, drift throttling and convergence diagnostics |

**Diagnosis**: instruction-fetch faults and bad-branch redirects in the log are self-healing runtime exceptions. There is no jetsam and no `SIGKILL` — **this is not OOM**. There is still no release candidate; CI artifacts are for debugging only.

## How it works

- **Embedded MonoVM**: the dylib carries a source-built arm64 Mono that runs only mod IL and does not take over game AOT code
- **IL2CPP bridge**: resolves `libil2cpp` / UnityFramework symbols at runtime to obtain class pointers, method pointers, and metadata
- **Hooks**: Dobby inline hooks; `R60/R61/R96b` merge `DobbyPrepare` / `DobbyCommit` / `DobbyDestroy` into the main dylib via a shim so upstream `DobbyDestroy` never writes back to signed code pages
- **W^X and self-write**: whole-page anonymization + thread freezing + `MAP_JIT` flipping with `vm_protect` / `sys_icache_invalidate` to patch code pages within iOS W^X rules
- **Bad-branch redirect**: chained `SIGSEGV` / `SIGBUS` handlers detect AOT bad branches via `x16/x17 == PC`, zeroed stack/PC pages, non-executable PC page `max`, ARM64 UDF instructions at PC, repeated `(LR,target)` confirmation, and CPU-read `LR-4` `bl`/`blr` decoding; PC is corrected to the real target, cap 4096
- **Cecil IL patch**: idempotent build-time IL patch on `Il2CppInterop.Runtime.dll` fixing proxy class resolution when `NativeClassPtr` is 0

## Multiplayer

The loader only runs the PC-equivalent mod and adds no network layer of its own. When mod versions and plugins match, multiplayer comes from the mod itself.

## Repository layout

```
src/mono_host/      embedded Mono host, W^X page flipping, bad-branch redirect, Dobby shim
src/mono_host/bepinex-core/   BepInEx / HarmonyX / Il2CppInterop managed assemblies
src/mono_host/prebuilt-interop/  prebuilt IL2CPP interop assemblies
tools/              injection, re-signing, Cecil IL patch tools
scripts/            Mono iOS cross-build and packaging scripts
.github/workflows/  build-ios.yml (device dylib), build.yml (desktop smoke test)
docs/               architecture, troubleshooting, status, quick start
```

## Building

The CI workflow **iOS 交叉编译 (arm64)** produces `libnebula_standard.dylib` (artifact `nebula-il2cpp-host-ios`).

Local builds need macOS + Xcode iPhoneOS SDK:

```bash
bash scripts/build_mono_ios.sh
bash src/mono_host/build_ios.sh "$HOME/mono-installs"
```

`build_ios.sh` enforces export checks for `mono_jit_init`, `DobbyHook`, `DobbyPrepare`, `DobbyDestroy`, `_SystemNative_IsATty`, and the `kernel32` no-op stubs; any missing symbol or extra `.dylib` aborts the build.

## Injection and signing

```bash
./tools/inject.sh <decryptedIPA>
```

The signature must include `com.apple.private.skip-library-validation`; otherwise iOS refuses to load the injected dylib (the game opens but the mod does nothing). Launch with a debugger attached to enable JIT (see [Quick start](QUICKSTART.en.md)).

## Documentation

- [Quick start](QUICKSTART.en.md)
- [Architecture](docs/ARCHITECTURE.en.md)
- [Logs and troubleshooting](docs/TROUBLESHOOTING.en.md)
- [On-device status](docs/STATUS.en.md)

## Third-party components

The host dylib is compiled with the following open-source components, each under its own license:

- Mono runtime: MIT
- Dobby (inline hook): Apache-2.0

Mod-side BepInEx, HarmonyX, and Il2CppInterop are not distributed by this repo; see their respective upstreams.

## License

GPL-3.0-only, see [LICENSE](LICENSE).
