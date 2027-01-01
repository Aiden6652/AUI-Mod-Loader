# On-device status and verification

[简体中文](STATUS.md) · [한국어](STATUS.ko.md)

> Last updated: 2027-01-01 / R290

## Test environment

| Item | Value |
|---|---|
| Device | iPad16,3 (M4) |
| OS | iOS 18.6 |
| JIT | Enabled (debugger attached) |
| Game | AOT IL2CPP, stock IPA (only the host dylib injected) |
| Mods | Stock BepInEx 6 / HarmonyX mod DLLs, untouched |

## Verification timeline

| Version | On-device result |
|---|---|
| R260 | `Error loading` gone; `PatchAll seq=339 ok=330`; identified hijacked `bl`, corrected PC to the real branch target |
| R261 | `PatchAll seq=339 ok=330`; 19 instruction-fetch faults all self-healed; tightened W^X fault fallback |
| R262 | `PatchAll seq=336 ok=328`; 10 instruction-fetch faults all self-healed; stopped misclassifying valid AOT prologues |
| R263 | Five consecutive `LR-4` reads returned 0; located `vm_read_overwrite` filling zeros on `__TEXT` in chained handlers |
| R264 | `PatchAll seq=339 ok=330`, `Chainloader startup complete`; CPU read of `LR-4` decoded `0x94011ea4`, 2 bad-branch redirects to real AOT targets |
| R265 | `PatchAll seq=339 ok=330`, `Chainloader startup complete`, 13 instruction-fetch faults all self-healed, 256 bad-branch redirects succeeded but hit the 256 cap; expanded criteria to non-executable PC pages |
| R266 | Cap raised to 4096; added `TryCast` / `UnboxUnsafe` `NativeClassPtr` fallback patch; on-device cap no longer saturates; surfaced `TryCast[Object]` exception |
| R267 | On-device retest (Low Power Mode off): `PatchAll seq=339 ok=330`, `Chainloader startup complete`, 283/4096 bad-branch redirects, `ArgumentException` gone; exposed null-`this` NRE in `UnityAction`2.op_Addition` and PC-on-UDF data-page crash |
| R268 | R267 on-device retest exposed a Cecil IL regression: `brtrue -> orig` skipped the R266 prefix, restoring `TryCast[Object]` `ArgumentException` and a 4096/4096 bad-branch cascade; injection order and final-IL stack verification fixed |
| R269 | R268 on-device `BUILD=eb68073b3ba4`: `Error loading [NebulaLoader]` gone, `mono_runtime_invoke` with no managed exception, `PatchAll seq=339 ok=330`, `Chainloader startup complete`, `sceneLoaded` launched the NOS coroutine; the same AOT `bl` swept a 1 MB anonymous data region in exact +0x790 steps 565/4096 times before PC landed on pointer data and leaked to UNKNOWN; added `(LR,target)` confirmation, pending retest |
| R290 | Stack pins `CreateObject` NRE to `GameObject::get_transform()` returning null; add by-name re-resolution fallback + pointer logging in `UnityEngine.CoreModule.dll` (normal path unchanged) |
| R291 | Added icall direct call + host diagnostics; self-review found icall-success fall-through, fixed in R294 |
| R292 | Fixed fall-through; on-device proof: get_transform icall resolved but calli stack order reversed caused SIGSEGV, fixed in R294 |
| R293 | Fixed calli stack order; on-device: icall threw Il2CppExceptionWrapper → SIGABRT, superseded by R294 by-name re-resolution |
| R294 | On-device proof: baked pointer nonzero but invoke=0 and by-name retry still 0; use il2cpp_resolve_icall + calli direct Unity icall, host hlog diagnostics; on icall hit branch past original invoke/R290 retry (no double ctor or result overwrite); R292b on-device: icall resolved but calli stack order reversed, swapped in R294; disable icall direct call; re-resolve unreadable baked MethodInfo by name and write back before original runtime_invoke; add page prot/max/share diagnostics |
| R294b/c | Fixed Mach field `sharing→shared`; replaced legacy R125 `vm_region_64` check with `vm_read_overwrite` readability probe; CI green, pending on-device verification |
| R295 | Generic MethodInfo by-name rebinding (`nebula_method_resolve`) + `Object::op_Inequality/op_Equality` fallback for the R245 unbound-methodPointer family; CI pending |
| R296 | Patch-chain refactor: dead icall branches removed, `EmitBynameRebind` + `run_patch` unified; 40 calls verified equivalent, IL/idempotency pass, pending CI & on-device |
| R289 | Exception chain now prints `Exception.StackTrace` + `Exception.ToString()` to pinpoint the frame-one `NullReferenceException` in the NOS loading coroutine (zero behavior change) |\n| R288 | Adds main-thread 120Hz equivalent per-frame `NebulaPump()` when Unity does not drive injected coroutines (self-exits on Unity takeover, zero skips/forgery) |\n| R287 | R285 misclassifies legal JIT W^X windows causing hits=1024/2048 livelock stalling MoveNext; now waits for PC page R-X and re-executes in place + 8-hit breaker (zero skips/forgery) |\n| R286 | R285 crash fixed and `IME ctor` first appears but `MoveNext` stays 0; heartbeat reads `_displayLink.timestamp` and calls official `createDisplayLink` only after 3 consecutive stalls (no UnityFramework modification/replacement) |\n| R285 | Bad-branch gate `pc_noexec270` now checks current `protection` (fixes R284 `prot=0x3 max=0x7` SIGBUS miss), redirecting to the original AOT target with zero skips/forgery |
| R284 | Fixes R283 illegal instrumentation IL (extra `pop` after void `Console.WriteLine` -> `InvalidProgramException` in `WrapToIl2Cpp`), adds IL stack verifier, and switches image symbolization to nearest base (zero behavior change) |
| R283 | Removes ineffective repeated Unity resume notifications, keeps read-only heartbeat; adds `[R283-M]` coroutine-driver probes and dyld image snapshot for t0 fp-chain symbolization to pinpoint the black screen (zero behavior change) |
| R282 | Uses official `-[UnityFramework pause:false]` to truly invoke UnityPause, KVC-restores appController._displayLink; no UnityFramework replacement or custom BRK, pending on-device NOS animation verification |
| R281 | R280 proves UnityPause dlsym is NULL and case=2 did not repair; switches to dlopen UnityFramework + KVC restore of UnityAppController._displayLink, pending on-device NOS loading animation verification |
| R280 | Upgrades R279 heartbeat/vsync probe into conditional auto-repair: case=1 rebuilds vsync driver, case=2 restores Unity frame callback; official native APIs only, no degradation, pending on-device black-screen verification |
| R278 | Rules out iPad screen size pushing NOS animation off-screen; pure-mach t0 PC pulse (125×8ms) distinguishes running vs halted Unity frames, no behavior change, pending on-device black-screen root cause |
| R277 | R276 on-device 20-byte restore `readback=OK`, bad-branch livelock gone, `PatchAll 339/330` + NOS `DebugTools` started, but all threads freeze in Mach trap waits; adds pure-mach grouped `(pc,lr,x16)` fp-chain deep sampling, no behavior change, pending on-device lock/port identification |
| R276 | Uses R274's `pre4=0x9025f551=adrp x17` to restore `4B4` to `0x17ffce4b` (`b 0x1a81de0`), 20 bytes total with per-word readback, fixing the hang from R274 leaving the stub's first instruction unrestored; keeps the infinite sampler; zero skips/forgery, PC-consistent multiplayer; pending retest |
| R275 | Fixes R274's hang sampler expiring after 60×0.5s=30s: loops forever dumping all threads' `pc/lr/sp/fp/x16/x17` and the target's current 16 bytes every 1s after restore, pinpointing the exact stopped instruction and any re-overwrite; zero skips/forgery, PC-consistent multiplayer; pending retest |
| R274 | Restores the full 16-byte AOT entry from IPA `0x1a8e4b8` with per-word readback, fixing residual hook stub tails left by R273's 8-byte restore; after restore, a pure-mach background thread dumps all threads' `pc/lr/sp/x16/x17` every 2s to locate hangs; zero skips/forgery, PC-consistent multiplayer; retains 65536 cap, drift throttling and convergence diagnostics; pending retest |

## Current conclusion

- The BepInEx chainloader runs on device up to `Chainloader startup complete`.
- Instruction-fetch faults and bad branches all self-heal; no jetsam / `SIGKILL` in the logs — **not OOM**.
- Still not a release candidate: R274 on-device `pre4=0x9025f551` (`adrp x17`) proves the 12-byte hook stub starts at `4B4`, which R274 left unrestored; R276 completes the 20-byte restore and keeps the infinite sampler, R276 on-device 20-byte restore succeeded and livelock gone; R277 grouped fp-stack sampling locates the post-restore global wait deadlock, pending retest.

## Next steps

1. R277 on-device retest: confirm `[R277] 分组` groups and t0 main-thread `fp#` path to identify the awaited lock/Mach port; if still frozen, send full `nebula_host.txt` and `nebula_trace.txt`.
2. If uncovered bad-branch patterns remain, extend criteria using `[R270] 坏跳转退回LR`, `PC_CTX` and `LR-4` evidence.
3. Cross-check with [iceInEx](https://github.com/Aiden6652/iceInEx), the native iOS port of the official full BepInEx 6 chain; once iceInEx passes on-device verification, replace Ice star's load chain with it.
